/*
 * ps5-savedata-tool
 *
 * PS5 越狱机游戏存档「备份 / 恢复」工具。
 *
 * 运行后在 PS5 上启动一个 HTTP 服务（默认 8080 端口），
 * 用浏览器访问即可：
 *   - 自动扫描常见存档目录并列出
 *   - 浏览文件系统、手动指定任意目录
 *   - 把选中的存档目录打包成 .tar 下载到电脑（备份）
 *   - 上传 .tar 解包到指定目录（恢复）
 *
 * 实现要点：
 *   - 用 ps5-payload-sdk 的 ps5/kernel.h 把进程根目录切到真实 vnode，
 *     从而逃逸 payload 沙箱、访问 /user 下的真实存档。
 *   - 用 libkernel_web 导出的 BSD socket 手写一个极简 HTTP 服务。
 *   - 归档格式为标准 tar（ustar，无压缩），电脑上用 7-Zip / tar 都能打开。
 *
 * 注意：PS5 存档在磁盘上是加密的，本工具做的是「原样打包 / 还原」，
 *       适合同一台机器上的备份恢复；跨机器恢复不一定可用。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <ps5/kernel.h>

#define HTTP_PORT      8080
#define MAX_ENTRIES    4096
#define MAX_PATH_LEN   1024
#define READ_CHUNK     65536

/* ---------------------------------------------------------------- 通知 */

typedef struct notify_request {
	char useless1[45];
	char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static void
notify(const char *msg)
{
	notify_request_t req;

	memset(&req, 0, sizeof(req));
	snprintf(req.message, sizeof(req.message), "%s", msg);
	sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

/* ------------------------------------------------------------ 基础工具 */

static int
send_all(int fd, const void *buf, size_t n)
{
	const char *p = buf;
	size_t off = 0;

	while (off < n) {
		ssize_t w = send(fd, p + off, n - off, 0);

		if (w <= 0) {
			return -1;
		}
		off += (size_t)w;
	}
	return 0;
}

static void
send_str(int fd, const char *s)
{
	send_all(fd, s, strlen(s));
}

/* HTTP 响应头（统一使用 Connection: close，发完就断开） */
static void
http_headers(int fd, const char *status, const char *ctype,
	     const char *extra)
{
	char buf[512];

	snprintf(buf, sizeof(buf),
		 "HTTP/1.1 %s\r\n"
		 "Content-Type: %s\r\n"
		 "Connection: close\r\n"
		 "Cache-Control: no-store\r\n"
		 "%s"
		 "\r\n",
		 status, ctype, extra ? extra : "");
	send_str(fd, buf);
}

static void
http_error(int fd, const char *status, const char *msg)
{
	char body[512];

	snprintf(body, sizeof(body), "{\"error\":\"%s\"}", msg);
	http_headers(fd, status, "application/json", NULL);
	send_str(fd, body);
}

/* URL 解码（就地输出到 dst） */
static void
url_decode(char *dst, const char *src)
{
	char *d = dst;

	while (*src) {
		if (*src == '%' && src[1] && src[2]) {
			char hex[3] = { src[1], src[2], 0 };
			*d++ = (char)strtol(hex, NULL, 16);
			src += 3;
		} else if (*src == '+') {
			*d++ = ' ';
			src++;
		} else {
			*d++ = *src++;
		}
	}
	*d = 0;
}

/* 大小写不敏感的子串查找 */
static char *
ci_strstr(const char *hay, const char *needle)
{
	size_t nl = strlen(needle);

	for (const char *p = hay; *p; p++) {
		size_t i = 0;

		while (i < nl && p[i] &&
		       tolower((unsigned char)p[i]) ==
		       tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == nl) {
			return (char *)p;
		}
	}
	return NULL;
}

/* 从 query 串里取某个参数（值会做 URL 解码） */
static int
get_param(const char *query, const char *key, char *out, size_t outsz)
{
	size_t kl = strlen(key);
	const char *p = query;

	while (p && *p) {
		const char *amp = strchr(p, '&');
		size_t seglen = amp ? (size_t)(amp - p) : strlen(p);

		if (seglen > kl && !strncmp(p, key, kl) && p[kl] == '=') {
			size_t vlen = seglen - kl - 1;
			char tmp[MAX_PATH_LEN * 3];

			if (vlen >= sizeof(tmp)) {
				vlen = sizeof(tmp) - 1;
			}
			memcpy(tmp, p + kl + 1, vlen);
			tmp[vlen] = 0;
			url_decode(out, tmp);
			if (strlen(out) >= outsz) {
				out[outsz - 1] = 0;
			}
			return 1;
		}
		p = amp ? amp + 1 : NULL;
	}
	return 0;
}

static const char *
base_name(const char *path)
{
	const char *p = strrchr(path, '/');

	return p ? p + 1 : path;
}

/* 递归创建目录（类似 mkdir -p） */
static int
mkpath(const char *path, mode_t mode)
{
	char tmp[MAX_PATH_LEN];
	size_t len;

	snprintf(tmp, sizeof(tmp), "%s", path);
	len = strlen(tmp);
	if (len && tmp[len - 1] == '/') {
		tmp[len - 1] = 0;
	}

	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			mkdir(tmp, mode);
			*p = '/';
		}
	}
	return mkdir(tmp, mode);
}

/* JSON 字符串转义 */
static void
json_escape(char *dst, size_t dstsz, const char *src)
{
	size_t o = 0;

	for (const char *p = src; *p && o + 8 < dstsz; p++) {
		unsigned char c = (unsigned char)*p;

		if (c == '"' || c == '\\') {
			dst[o++] = '\\';
			dst[o++] = (char)c;
		} else if (c == '\n') {
			dst[o++] = '\\';
			dst[o++] = 'n';
		} else if (c == '\r' || c == '\t') {
			dst[o++] = ' ';
		} else if (c < 0x20) {
			/* 跳过其它控制字符 */
		} else {
			dst[o++] = (char)c;
		}
	}
	dst[o] = 0;
}

/* --------------------------------------------------------------- tar 写 */

struct tar_hdr {
	char name[100];
	char mode[8];
	char uid[8];
	char gid[8];
	char size[12];
	char mtime[12];
	char chksum[8];
	char typeflag;
	char linkname[100];
	char magic[6];
	char version[2];
	char uname[32];
	char gname[32];
	char devmajor[8];
	char devminor[8];
	char prefix[155];
	char pad[12];
};

static void
to_octal(char *p, size_t n, unsigned long long v)
{
	p[n - 1] = '\0';
	for (size_t i = n - 1; i-- > 0;) {
		p[i] = (char)('0' + (v & 7));
		v >>= 3;
	}
}

/* 写入一个 tar 头块；name 过长时先写 GNU LongLink（typeflag 'L'） */
static int
tar_write_header(int out, const char *name, unsigned long long size,
		 char typeflag)
{
	struct tar_hdr h;
	size_t nlen = strlen(name);

	if (nlen > 100) {
		/* GNU long name 扩展 */
		struct tar_hdr lh;

		memset(&lh, 0, sizeof(lh));
		strncpy(lh.name, "././@LongLink", sizeof(lh.name) - 1);
		to_octal(lh.mode, sizeof(lh.mode), 0644);
		to_octal(lh.uid, sizeof(lh.uid), 0);
		to_octal(lh.gid, sizeof(lh.gid), 0);
		to_octal(lh.size, sizeof(lh.size), nlen + 1);
		to_octal(lh.mtime, sizeof(lh.mtime), 0);
		lh.typeflag = 'L';
		memcpy(lh.magic, "ustar", 6);
		lh.version[0] = '0';
		lh.version[1] = '0';

		unsigned long long sum = 0;
		memset(lh.chksum, ' ', sizeof(lh.chksum));
		for (size_t i = 0; i < sizeof(lh); i++) {
			sum += (unsigned char)((char *)&lh)[i];
		}
		snprintf(lh.chksum, 7, "%06llo", sum);

		if (send_all(out, &lh, sizeof(lh)) < 0) {
			return -1;
		}
		/* 长名字本身，补齐到 512 边界 */
		size_t pad = 512 - ((nlen + 1) % 512);
		if (send_all(out, name, nlen + 1) < 0) {
			return -1;
		}
		static const char zeros[512] = { 0 };
		if (pad != 512 && send_all(out, zeros, pad) < 0) {
			return -1;
		}
	}

	memset(&h, 0, sizeof(h));
	if (nlen > 100) {
		/* 头里的 name 字段放不下，截断（长名字已经由上面的 'L' 给出） */
		strncpy(h.name, name + (nlen - 99), 99);
	} else {
		strncpy(h.name, name, sizeof(h.name) - 1);
	}
	to_octal(h.mode, sizeof(h.mode), 0644);
	to_octal(h.uid, sizeof(h.uid), 0);
	to_octal(h.gid, sizeof(h.gid), 0);
	to_octal(h.size, sizeof(h.size), size);
	to_octal(h.mtime, sizeof(h.mtime), 0);
	h.typeflag = typeflag;
	memcpy(h.magic, "ustar", 6);
	h.version[0] = '0';
	h.version[1] = '0';

	unsigned long long sum = 0;
	memset(h.chksum, ' ', sizeof(h.chksum));
	for (size_t i = 0; i < sizeof(h); i++) {
		sum += (unsigned char)((char *)&h)[i];
	}
	snprintf(h.chksum, 7, "%06llo", sum);

	return send_all(out, &h, sizeof(h));
}

/* 递归把目录 dir 写入 tar（归档里顶层名字为 arcname） */
static int
tar_add_tree(int out, const char *dir, const char *arcname)
{
	DIR *d;
	struct dirent *de;
	size_t namebuf_len = strlen(arcname) + 1;

	/* 目录项本身，名字以 '/' 结尾 */
	char dirname[MAX_PATH_LEN];
	snprintf(dirname, sizeof(dirname), "%s/", arcname);
	if (tar_write_header(out, dirname, 0, '5') < 0) {
		return -1;
	}

	if (!(d = opendir(dir))) {
		printf("[tar] opendir %s: %s\n", dir, strerror(errno));
		return -1;
	}

	while ((de = readdir(d))) {
		char fspath[MAX_PATH_LEN];
		char arcpath[MAX_PATH_LEN];
		struct stat st;

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
			continue;
		}
		snprintf(fspath, sizeof(fspath), "%s/%s", dir, de->d_name);
		snprintf(arcpath, sizeof(arcpath), "%s/%s", arcname, de->d_name);

		if (lstat(fspath, &st)) {
			continue;
		}

		if (S_ISDIR(st.st_mode)) {
			namebuf_len += strlen(de->d_name) + 2;
			tar_add_tree(out, fspath, arcpath);
		} else if (S_ISREG(st.st_mode)) {
			int fd = open(fspath, O_RDONLY);
			char buf[READ_CHUNK];
			unsigned long long left = (unsigned long long)st.st_size;

			if (fd < 0) {
				continue;
			}
			if (tar_write_header(out, arcpath, left, '0') < 0) {
				close(fd);
				return -1;
			}
			while (left > 0) {
				size_t want = left > sizeof(buf) ?
					sizeof(buf) : (size_t)left;
				ssize_t r = read(fd, buf, want);

				if (r <= 0) {
					break;
				}
				if (send_all(out, buf, (size_t)r) < 0) {
					close(fd);
					return -1;
				}
				left -= (unsigned long long)r;
			}
			close(fd);
			/* 补齐到 512 边界 */
			size_t rem = (size_t)(st.st_size % 512);
			if (rem) {
				static const char zeros[512] = { 0 };
				if (send_all(out, zeros, 512 - rem) < 0) {
					return -1;
				}
			}
		}
	}
	closedir(d);
	(void)namebuf_len;
	return 0;
}

/* --------------------------------------------------------------- tar 读 */

/* 从 HTTP body 读取字节的小缓冲 */
typedef struct {
	int fd;
	unsigned char *pre;
	size_t prelen;
	size_t prepos;
} body_t;

static ssize_t
body_read(body_t *b, void *out, size_t n)
{
	unsigned char *dst = out;
	size_t got = 0;

	while (got < n) {
		if (b->prepos < b->prelen) {
			size_t avail = b->prelen - b->prepos;
			size_t take = (n - got) < avail ? (n - got) : avail;

			memcpy(dst + got, b->pre + b->prepos, take);
			b->prepos += take;
			got += take;
			continue;
		}
		ssize_t r = recv(b->fd, dst + got, n - got, 0);

		if (r <= 0) {
			break;
		}
		got += (size_t)r;
	}
	return (ssize_t)got;
}

static int
read_exact(body_t *b, void *out, size_t n)
{
	size_t got = 0;

	while (got < n) {
		ssize_t r = body_read(b, (char *)out + got, n - got);

		if (r <= 0) {
			return -1;
		}
		got += (size_t)r;
	}
	return 0;
}

/* 校验归档内的相对路径，拒绝 .. 与绝对路径 */
static int
safe_relpath(const char *name)
{
	if (!name[0] || name[0] == '/') {
		return 0;
	}
	const char *p = name;
	while (p && *p) {
		const char *sep = strchr(p, '/');
		size_t seg = sep ? (size_t)(sep - p) : strlen(p);

		if (seg == 0 && sep) {
			return 0;
		}
		if (seg == 2 && p[0] == '.' && p[1] == '.') {
			return 0;
		}
		p = sep ? sep + 1 : NULL;
	}
	return 1;
}

/* 把 tar 流解包到 destdir */
static int
tar_extract(body_t *b, const char *destdir)
{
	char hdr[512];
	char longname[MAX_PATH_LEN];
	int have_long = 0;
	int zero_blocks = 0;

	longname[0] = 0;

	for (;;) {
		if (read_exact(b, hdr, 512) < 0) {
			return 0; /* 流结束 */
		}
		/* 全零块表示归档结束（连续两个） */
		int allzero = 1;
		for (int i = 0; i < 512; i++) {
			if (hdr[i]) {
				allzero = 0;
				break;
			}
		}
		if (allzero) {
			if (++zero_blocks >= 2) {
				return 0;
			}
			continue;
		}
		zero_blocks = 0;

		struct tar_hdr *h = (struct tar_hdr *)hdr;
		char name[256];

		if (have_long) {
			snprintf(name, sizeof(name), "%s", longname);
			have_long = 0;
		} else {
			memcpy(name, h->name, 100);
			name[100] = 0;
			if (h->prefix[0]) {
				char pfx[156];
				memcpy(pfx, h->prefix, 155);
				pfx[155] = 0;
				char merged[256];
				snprintf(merged, sizeof(merged), "%s/%s", pfx, name);
				snprintf(name, sizeof(name), "%s", merged);
			}
		}

		unsigned long long size = strtoull(h->size, NULL, 8);
		unsigned long long padded = (size + 511) & ~511ULL;

		if (h->typeflag == 'L') {
			size_t take = size < sizeof(longname) - 1 ?
				(size_t)size : sizeof(longname) - 1;
			if (read_exact(b, longname, take) < 0) {
				return -1;
			}
			longname[take] = 0;
			/* 去掉可能的结尾 NUL */
			size_t l = strlen(longname);
			while (l && longname[l - 1] == '\n') {
				longname[--l] = 0;
			}
			have_long = 1;
			/* 跳过该块的填充 */
			{
				unsigned long long pad = padded - take;
				char skip[512];
				while (pad > 0) {
					size_t c = pad > sizeof(skip) ?
						sizeof(skip) : (size_t)pad;
					if (read_exact(b, skip, c) < 0) {
						return -1;
					}
					pad -= c;
				}
			}
			continue;
		}

		if (!safe_relpath(name)) {
			printf("[tar] skip unsafe path: %s\n", name);
			/* 跳过数据 */
			unsigned long long skip = padded;
			char junk[READ_CHUNK];
			while (skip > 0) {
				size_t c = skip > sizeof(junk) ?
					sizeof(junk) : (size_t)skip;
				if (read_exact(b, junk, c) < 0) {
					return -1;
				}
				skip -= c;
			}
			continue;
		}

		char dest[MAX_PATH_LEN];
		snprintf(dest, sizeof(dest), "%s/%s", destdir, name);

		if (h->typeflag == '5') {
			mkpath(dest, 0755);
			continue;
		}
		if (h->typeflag == '0' || h->typeflag == '\0') {
			/* 确保父目录存在 */
			char parent[MAX_PATH_LEN];
			snprintf(parent, sizeof(parent), "%s", dest);
			char *sl = strrchr(parent, '/');
			if (sl) {
				*sl = 0;
				mkpath(parent, 0755);
			}

			int fd = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (fd < 0) {
				printf("[tar] open %s: %s\n", dest,
				       strerror(errno));
				/* 还是要读掉数据以保持流同步 */
				unsigned long long skip = padded;
				char junk[READ_CHUNK];
				while (skip > 0) {
					size_t c = skip > sizeof(junk) ?
						sizeof(junk) : (size_t)skip;
					if (read_exact(b, junk, c) < 0) {
						return -1;
					}
					skip -= c;
				}
				continue;
			}
			unsigned long long left = size;
			char data[READ_CHUNK];
			while (left > 0) {
				size_t c = left > sizeof(data) ?
					sizeof(data) : (size_t)left;
				if (read_exact(b, data, c) < 0) {
					close(fd);
					return -1;
				}
				if (write(fd, data, c) < 0) {
					break;
				}
				left -= c;
			}
			close(fd);
			/* 跳过填充 */
			{
				unsigned long long pad = padded - size;
				char junk[512];
				while (pad > 0) {
					size_t c = pad > sizeof(junk) ?
						sizeof(junk) : (size_t)pad;
					if (read_exact(b, junk, c) < 0) {
						return -1;
					}
					pad -= c;
				}
			}
			continue;
		}

		/* 其它类型（符号链接等）直接跳过数据 */
		{
			unsigned long long skip = padded;
			char junk[READ_CHUNK];
			while (skip > 0) {
				size_t c = skip > sizeof(junk) ?
					sizeof(junk) : (size_t)skip;
				if (read_exact(b, junk, c) < 0) {
					return -1;
				}
				skip -= c;
			}
		}
	}
}

/* ----------------------------------------------------------- 目录相关 */

/* 列出目录下的子项（目录/文件），输出 JSON 数组 */
static void
handle_list(int fd, const char *path)
{
	DIR *d;
	struct dirent *de;

	if (!(d = opendir(path))) {
		http_error(fd, "404 Not Found", "cannot open directory");
		return;
	}

	http_headers(fd, "200 OK", "application/json", NULL);
	char head[1200];
	char escp[MAX_PATH_LEN * 2];
	json_escape(escp, sizeof(escp), path);
	snprintf(head, sizeof(head), "{\"path\":\"%s\",\"entries\":[", escp);
	send_str(fd, head);

	int first = 1;
	int shown = 0;
	while ((de = readdir(d)) && shown < MAX_ENTRIES) {
		char full[MAX_PATH_LEN];
		struct stat st;
		char esc[MAX_PATH_LEN * 2];
		char item[MAX_PATH_LEN * 2 + 64];

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
			continue;
		}
		snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
		if (stat(full, &st)) {
			continue;
		}
		json_escape(esc, sizeof(esc), de->d_name);
		snprintf(item, sizeof(item),
			 "%s{\"name\":\"%s\",\"type\":\"%s\",\"size\":%llu}",
			 first ? "" : ",", esc,
			 S_ISDIR(st.st_mode) ? "dir" : "file",
			 (unsigned long long)st.st_size);
		send_str(fd, item);
		first = 0;
		shown++;
	}
	closedir(d);
	send_str(fd, "]}");
}

/* 判断一个目录是否像「某游戏的一套存档」：里面可能有若干文件 */
static void
scan_container(int fd, const char *container, int *first)
{
	DIR *d = opendir(container);

	if (!d) {
		return;
	}

	struct dirent *de;
	while ((de = readdir(d))) {
		char full[MAX_PATH_LEN];
		struct stat st;
		char escn[MAX_PATH_LEN * 2], escp[MAX_PATH_LEN * 2];
		char item[MAX_PATH_LEN * 4 + 64];

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
			continue;
		}
		snprintf(full, sizeof(full), "%s/%s", container, de->d_name);
		if (stat(full, &st) || !S_ISDIR(st.st_mode)) {
			continue;
		}
		json_escape(escn, sizeof(escn), de->d_name);
		json_escape(escp, sizeof(escp), full);
		snprintf(item, sizeof(item),
			 "%s{\"name\":\"%s\",\"path\":\"%s\"}",
			 *first ? "" : ",", escn, escp);
		send_str(fd, item);
		*first = 0;
	}
	closedir(d);
}

/* 扫描常见存档目录 */
static void
handle_scan(int fd)
{
	static const char *containers[] = {
		"/user/savedata",
		NULL
	};

	http_headers(fd, "200 OK", "application/json", NULL);
	send_str(fd, "[");

	int first = 1;

	for (int i = 0; containers[i]; i++) {
		scan_container(fd, containers[i], &first);
	}

	/* /user/home/<uid>/savedata */
	DIR *home = opendir("/user/home");

	if (home) {
		struct dirent *de;
		while ((de = readdir(home))) {
			char cont[MAX_PATH_LEN];

			if (de->d_name[0] == '.') {
				continue;
			}
			snprintf(cont, sizeof(cont), "/user/home/%s/savedata",
				 de->d_name);
			scan_container(fd, cont, &first);
		}
		closedir(home);
	}

	send_str(fd, "]");
}

/* 备份：把 path 目录打包成 tar 直接写到 socket */
static void
handle_backup(int fd, const char *path)
{
	struct stat st;

	if (stat(path, &st) || !S_ISDIR(st.st_mode)) {
		http_error(fd, "404 Not Found", "not a directory");
		return;
	}

	char fname[300];
	snprintf(fname, sizeof(fname), "%s.tar", base_name(path));

	char extra[400];
	snprintf(extra, sizeof(extra),
		 "Content-Disposition: attachment; filename=\"%s\"\r\n", fname);

	printf("[backup] %s -> %s\n", path, fname);
	http_headers(fd, "200 OK", "application/x-tar", extra);

	if (tar_add_tree(fd, path, base_name(path)) < 0) {
		printf("[backup] failed midway\n");
	}
	/* 两个零块结束归档 */
	static const char zeros[1024] = { 0 };
	send_all(fd, zeros, sizeof(zeros));
}

/* 恢复：读取 body 里的 tar 解包到 path */
static void
handle_restore(int fd, const char *path, body_t *body)
{
	if (mkpath(path, 0755) && errno != EEXIST) {
		http_error(fd, "500 Internal Server Error",
			   "cannot create target directory");
		return;
	}

	printf("[restore] extracting into %s\n", path);
	int rc = tar_extract(body, path);

	http_headers(fd, "200 OK", "application/json", NULL);
	if (rc < 0) {
		send_str(fd, "{\"ok\":false,\"error\":\"extract failed\"}");
	} else {
		char msg[MAX_PATH_LEN + 64];
		char esc[MAX_PATH_LEN * 2];
		json_escape(esc, sizeof(esc), path);
		snprintf(msg, sizeof(msg), "{\"ok\":true,\"path\":\"%s\"}", esc);
		send_str(fd, msg);
	}
}

/* ------------------------------------------------------------ HTTP 服务 */

static const char INDEX_HTML[] =
"<!DOCTYPE html>\n"
"<html lang='zh-CN'>\n"
"<head>\n"
"<meta charset='utf-8'>\n"
"<meta name='viewport' content='width=device-width, initial-scale=1'>\n"
"<title>PS5 存档备份 / 恢复</title>\n"
"<style>\n"
":root{color-scheme:dark}\n"
"*{box-sizing:border-box}\n"
"body{font-family:-apple-system,'Segoe UI',Roboto,sans-serif;margin:0;background:#0f1115;color:#e6e6e6}\n"
"header{padding:16px 20px;background:#171a21;border-bottom:1px solid #2a2f3a}\n"
"h1{font-size:17px;margin:0}\n"
".wrap{padding:18px;max-width:980px;margin:0 auto}\n"
".card{background:#171a21;border:1px solid #2a2f3a;border-radius:10px;padding:16px;margin-bottom:16px}\n"
".card h2{font-size:13px;margin:0 0 12px;color:#9aa4b2;text-transform:uppercase;letter-spacing:.6px}\n"
"table{width:100%;border-collapse:collapse}\n"
"td,th{text-align:left;padding:8px 6px;border-bottom:1px solid #232833;font-size:13px;vertical-align:top}\n"
".path{color:#7f8b9c;word-break:break-all;font-family:ui-monospace,Consolas,monospace;font-size:12px}\n"
"button{background:#2b6cff;color:#fff;border:0;border-radius:6px;padding:7px 12px;cursor:pointer;font-size:13px}\n"
"button.ghost{background:#222834}\n"
"button:hover{filter:brightness(1.12)}\n"
"input[type=text]{width:100%;padding:9px 10px;border-radius:6px;border:1px solid #2a2f3a;background:#0f1115;color:#e6e6e6;font-family:ui-monospace,Consolas,monospace;font-size:13px}\n"
".row{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin-bottom:10px}\n"
".row>.grow{flex:1;min-width:240px}\n"
"#log{white-space:pre-wrap;font-family:ui-monospace,Consolas,monospace;font-size:12px;color:#9aa4b2;max-height:180px;overflow:auto;margin:0}\n"
"#browser{display:none;margin-top:12px;border-top:1px solid #232833;padding-top:12px}\n"
".badge{font-size:12px;color:#7f8b9c}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"<header><h1>PS5 存档备份 / 恢复</h1></header>\n"
"<div class='wrap'>\n"
"<div class='card'>\n"
"<h2>检测到的存档</h2>\n"
"<div class='row'><button onclick='loadScan()'>重新扫描</button><span class='badge' id='scaninfo'></span></div>\n"
"<div id='saves'><em class='badge'>加载中...</em></div>\n"
"</div>\n"
"<div class='card'>\n"
"<h2>手动指定目录</h2>\n"
"<div class='row'>\n"
"<input type='text' id='path' class='grow' placeholder='/user/savedata/CUSA00000'>\n"
"<button class='ghost' onclick='browsePath()'>浏览</button>\n"
"<button onclick='doBackup()'>备份下载</button>\n"
"<button class='ghost' onclick='pickFile()'>恢复上传</button>\n"
"<input type='file' id='file' style='display:none' onchange='onFileChosen()'>\n"
"</div>\n"
"<div class='badge'>备份：把上面这个目录打包成 .tar 下载；恢复：把 .tar 解包到上面这个目录。</div>\n"
"<div id='browser'>\n"
"<div class='row'><button class='ghost' onclick='browseUp()'>.. 上级目录</button><button onclick='chooseDir()'>选择当前目录</button></div>\n"
"<div class='badge' id='bc'></div>\n"
"<div id='bbody'></div>\n"
"</div>\n"
"</div>\n"
"<div class='card'>\n"
"<h2>日志</h2>\n"
"<pre id='log'></pre>\n"
"</div>\n"
"</div>\n"
"<script>\n"
"var saves=[];var bents=[];var bpath='';\n"
"function log(m){var el=document.getElementById('log');el.textContent+=m+'\\n';el.scrollTop=el.scrollHeight;}\n"
"function esc(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');}\n"
"function loadScan(){document.getElementById('scaninfo').textContent='扫描中...';\n"
"fetch('/api/scan').then(function(r){return r.json();}).then(function(list){\n"
"saves=list;var h='';var i;\n"
"if(!list.length){h='<em class=badge>未发现常见存档目录，请用下面「手动指定目录」。</em>';}\n"
"else{h='<table><tr><th>名称 / 标题</th><th>路径</th><th></th></tr>';\n"
"for(i=0;i<list.length;i++){h+='<tr><td>'+esc(list[i].name)+'</td><td class=path>'+esc(list[i].path)+'</td><td><button onclick=backupIdx('+i+')>备份</button> <button class=ghost onclick=setPathIdx('+i+')>选用</button></td></tr>';}\n"
"h+='</table>';}\n"
"document.getElementById('saves').innerHTML=h;\n"
"document.getElementById('scaninfo').textContent='共 '+list.length+' 项';\n"
"log('扫描完成，共 '+list.length+' 项');\n"
"}).catch(function(e){log('扫描失败: '+e);});}\n"
"function backupIdx(i){doBackupPath(saves[i].path);}\n"
"function setPathIdx(i){document.getElementById('path').value=saves[i].path;}\n"
"function doBackup(){doBackupPath(document.getElementById('path').value.trim());}\n"
"function doBackupPath(p){if(!p){log('请先指定目录');return;}log('开始下载备份: '+p);window.location='/api/backup?path='+encodeURIComponent(p);}\n"
"function parentOf(p){if(p.length>1&&p.charAt(p.length-1)=='/'){p=p.substring(0,p.length-1);}var i=p.lastIndexOf('/');if(i<=0){return '/';}return p.substring(0,i);}\n"
"function browsePath(){browse(document.getElementById('path').value.trim());}\n"
"function browseUp(){browse(parentOf(bpath));}\n"
"function browse(p){if(!p){p='/';}\n"
"fetch('/api/list?path='+encodeURIComponent(p)).then(function(r){return r.json();}).then(function(o){\n"
"bpath=o.path;bents=o.entries;document.getElementById('browser').style.display='block';document.getElementById('bc').textContent=bpath;\n"
"var h='<table>';var i;\n"
"for(i=0;i<bents.length;i++){var e=bents[i];\n"
"if(e.type=='dir'){h+='<tr><td><button class=ghost onclick=browseIdx('+i+')>'+esc(e.name)+'/</button></td><td class=path>dir</td></tr>';}\n"
"else{h+='<tr><td>'+esc(e.name)+'</td><td class=path>'+e.size+' B</td></tr>';}}\n"
"h+='</table>';document.getElementById('bbody').innerHTML=h;\n"
"document.getElementById('path').value=bpath;log('浏览: '+bpath);\n"
"}).catch(function(e){log('浏览失败: '+e);});}\n"
"function browseIdx(i){var e=bents[i];var c=(bpath=='/')?(bpath+e.name):(bpath+'/'+e.name);browse(c);}\n"
"function chooseDir(){document.getElementById('path').value=bpath;document.getElementById('browser').style.display='none';log('已选择: '+bpath);}\n"
"function pickFile(){document.getElementById('file').click();}\n"
"function onFileChosen(){var f=document.getElementById('file').files[0];if(!f){return;}\n"
"var p=document.getElementById('path').value.trim();if(!p){log('请先指定恢复到的目录');return;}\n"
"log('上传恢复中: '+f.name+' -> '+p);\n"
"fetch('/api/restore?path='+encodeURIComponent(p),{method:'POST',body:f}).then(function(r){return r.text();}).then(function(t){log('恢复结果: '+t);}).catch(function(e){log('恢复失败: '+e);});}\n"
"loadScan();\n"
"</script>\n"
"</body>\n"
"</html>\n";

static void
handle_client(int fd)
{
	char req[16384];
	size_t total = 0;
	ssize_t n;
	char *hdr_end = NULL;

	/* 读取请求头 */
	while (total < sizeof(req) - 1) {
		n = recv(fd, req + total, sizeof(req) - 1 - total, 0);
		if (n <= 0) {
			return;
		}
		total += (size_t)n;
		req[total] = 0;
		if ((hdr_end = strstr(req, "\r\n\r\n"))) {
			break;
		}
	}
	if (!hdr_end) {
		return;
	}

	/* 解析请求行 */
	char method[16] = { 0 }, url[2048] = { 0 };
	if (sscanf(req, "%15s %2047s", method, url) != 2) {
		return;
	}

	/* 拆出 query */
	char *query = strchr(url, '?');
	if (query) {
		*query++ = 0;
	}

	size_t body_have = total - (size_t)(hdr_end + 4 - req);

	/* 处理 Expect: 100-continue */
	if (ci_strstr(req, "expect:") && ci_strstr(req, "100-continue")) {
		send_str(fd, "HTTP/1.1 100 Continue\r\n\r\n");
	}

	if (!strcmp(method, "GET")) {
		if (!strcmp(url, "/") || !strcmp(url, "/index.html")) {
			http_headers(fd, "200 OK", "text/html; charset=utf-8",
				     NULL);
			send_all(fd, INDEX_HTML, sizeof(INDEX_HTML) - 1);
		} else if (!strcmp(url, "/api/scan")) {
			handle_scan(fd);
		} else if (!strcmp(url, "/api/list")) {
			char path[MAX_PATH_LEN] = "/";
			get_param(query, "path", path, sizeof(path));
			handle_list(fd, path);
		} else if (!strcmp(url, "/api/backup")) {
			char path[MAX_PATH_LEN] = "";
			get_param(query, "path", path, sizeof(path));
			if (!path[0]) {
				http_error(fd, "400 Bad Request", "missing path");
			} else {
				handle_backup(fd, path);
			}
		} else {
			http_error(fd, "404 Not Found", "no such endpoint");
		}
	} else if (!strcmp(method, "POST")) {
		if (!strcmp(url, "/api/restore")) {
			char path[MAX_PATH_LEN] = "";
			get_param(query, "path", path, sizeof(path));
			if (!path[0]) {
				http_error(fd, "400 Bad Request", "missing path");
			} else {
				body_t body;
				body.fd = fd;
				body.pre = (unsigned char *)(hdr_end + 4);
				body.prelen = body_have;
				body.prepos = 0;
				handle_restore(fd, path, &body);
			}
		} else {
			http_error(fd, "404 Not Found", "no such endpoint");
		}
	} else {
		http_error(fd, "405 Method Not Allowed", "unsupported method");
	}
}

/* 拿一个能连外网的本机地址（用于提示访问 URL），失败返回 NULL */
static const char *
local_ip(void)
{
	static char ip[32];
	int s = socket(AF_INET, SOCK_DGRAM, 0);

	if (s < 0) {
		return NULL;
	}
	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(53);
	dst.sin_addr.s_addr = inet_addr("1.1.1.1");
	if (connect(s, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
		struct sockaddr_in me;
		socklen_t len = sizeof(me);
		if (getsockname(s, (struct sockaddr *)&me, &len) == 0) {
			snprintf(ip, sizeof(ip), "%s", inet_ntoa(me.sin_addr));
			close(s);
			return ip;
		}
	}
	close(s);
	return NULL;
}

int
main(int argc, char *argv[])
{
	int port = HTTP_PORT;

	if (argc > 1) {
		port = atoi(argv[1]);
		if (port <= 0 || port > 65535) {
			port = HTTP_PORT;
		}
	}

	signal(SIGPIPE, SIG_IGN);

	/* 把进程根目录切到真实 vnode，才能访问 /user 下的存档 */
	pid_t pid = getpid();
	intptr_t orig = kernel_get_proc_rootdir(pid);
	if (kernel_set_proc_rootdir(pid, kernel_get_root_vnode()) == 0) {
		printf("[init] root dir escaped (was %p)\n", (void *)orig);
	} else {
		printf("[init] root dir escape failed, using jail root\n");
	}

	int ls = socket(AF_INET, SOCK_STREAM, 0);
	if (ls < 0) {
		printf("[init] socket: %s\n", strerror(errno));
		return 1;
	}
	int one = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	addr.sin_addr.s_addr = htonl(INADDR_ANY);

	if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		printf("[init] bind %d: %s\n", port, strerror(errno));
		return 1;
	}
	if (listen(ls, 16) < 0) {
		printf("[init] listen: %s\n", strerror(errno));
		return 1;
	}

	const char *ip = local_ip();
	char msg[128];
	if (ip) {
		snprintf(msg, sizeof(msg), "存档工具已启动: http://%s:%d", ip,
			 port);
	} else {
		snprintf(msg, sizeof(msg), "存档工具已启动，端口 %d", port);
	}
	printf("[init] %s\n", msg);
	notify(msg);

	for (;;) {
		int c = accept(ls, NULL, NULL);

		if (c < 0) {
			if (errno == EINTR) {
				continue;
			}
			printf("[srv] accept: %s\n", strerror(errno));
			continue;
		}
		handle_client(c);
		close(c);
	}

	return 0;
}
