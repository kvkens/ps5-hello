#include <stdio.h>
#include <string.h>

/*
 * PS5 自制程序 (payload) 的 hello world。
 *
 * 编译出来是一个 ELF，由越狱环境里的 ELF 加载器
 * (ps5-payload-dev 的 elfldr / GoldHEN 的 payload 加载器) 加载执行。
 *
 * 说明：
 *   - payload 没有终端窗口。printf 的内容不会显示在屏幕上，
 *     它只会写进 PS5 的内核日志 (klog)。在电脑上这样查看：
 *         nc <PS5_IP> 3232
 *   - 要在 PS5 屏幕上看到提示，必须调用系统的"通知"接口
 *     sceKernelSendNotificationRequest，它会在右上角弹一个 toast。
 */

/* 系统通知请求结构体：前 45 字节是内部保留字段，之后是消息正文 */
typedef struct notify_request {
	char useless1[45];
	char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

int
main(int argc, char *argv[])
{
	notify_request_t req;

	/* 1) 内核日志（可在电脑上用 nc <PS5_IP> 3232 查看，便于调试） */
	printf("Hello, PS5 World!\n");
	printf("argc = %d\n", argc);
	for (int i = 0; i < argc; i++) {
		printf("  argv[%d] = %s\n", i, argv[i]);
	}
	fflush(stdout);

	/* 2) 屏幕通知（PS5 右上角弹出的 toast） */
	memset(&req, 0, sizeof(req));
	snprintf(req.message, sizeof(req.message), "Hello, PS5 World!");

	return sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}
