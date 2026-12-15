# ps5-hello

面向**越狱 PS5** 的自制程序（payload）示例。

运行后在 PS5 屏幕右上角弹出系统通知 `Hello, PS5 World!`，同时把运行日志写入 PS5 内核日志（klog）。

## 为什么要用通知而不是 printf

payload 没有终端窗口。`printf` 的内容**不会显示在屏幕上**，它只会写进 PS5 的内核日志（klog）。

要在屏幕上看到提示，必须调用系统通知接口 `sceKernelSendNotificationRequest`，它会在屏幕右上角弹出一个 toast —— 本程序就是这么做的。

## 环境要求

- 已越狱的 PS5，且运行有 ELF 加载器，例如：
  - [ps5-payload-elfldr](https://github.com/ps5-payload-dev/elfldr)
  - [ps5-payload-websrv](https://github.com/ps5-payload-dev/websrv)
  - [bdj-ipv6-hen](https://github.com/ps5-payload-dev/bdj-ipv6-hen)
- 编译工具链： [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk)

## 编译

### Linux / macOS

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make
```

### Windows

本仓库自带脚本，双击 `build.cmd` 即可；或在命令行执行：

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

默认把 `main.c` 编译成 `hello.elf`，也可指定文件：

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1 -Source main.c -Output hello.elf
```

> Windows 脚本假定工具链位于 `D:\dev\`：
> - `D:\dev\ps5-payload-sdk`
> - `D:\dev\llvm-mingw-20240917-ucrt-x86_64`
> - `D:\dev\clangshim`
>
> 若你的路径不同，请修改 `build.ps1` 顶部的变量。

## 运行

把 `hello.elf` 发送到 PS5 的 **9021** 端口（ELF 加载器监听的端口）：

```sh
# 用 netcat
nc <PS5_IP> 9021 < hello.elf

# 或用 socat
socat -t 9999999 - TCP:<PS5_IP>:9021 < hello.elf

# 或用 SDK 自带的部署脚本
export PS5_HOST=<PS5_IP>
export PS5_PORT=9021
"$PS5_PAYLOAD_SDK/bin/prospero-deploy" hello.elf
```

发送成功后，PS5 屏幕右上角会出现通知。

## 存档备份 / 恢复工具

`savedata-tool/` 目录下是一个游戏存档备份、恢复工具，带 **Web 操作页面**。

### 功能

- 运行后在 PS5 上启动 HTTP 服务（默认 **8080** 端口），并弹通知告知访问地址
- 自动扫描常见存档目录（`/user/savedata`、`/user/home/*/savedata`）并列在网页上
- 支持浏览文件系统、手动指定任意目录
- **备份**：把选中的存档目录打包成 `.tar` 直接下载到电脑
- **恢复**：上传 `.tar` 并解包到指定目录

> 说明：PS5 存档在磁盘上是加密的，本工具做的是「原样打包 / 还原」，适合同一台机器上的备份恢复；跨机器恢复不一定可用。

### 编译

```powershell
# 双击 savedata-tool\build.cmd，或：
powershell -ExecutionPolicy Bypass -File savedata-tool\build.ps1
```

产物为 `savedata-tool/savedata-tool.elf`。

### 运行

```sh
nc <PS5_IP> 9021 < savedata-tool/savedata-tool.elf
```

之后在电脑浏览器打开弹出的地址（`http://<PS5_IP>:8080/`）即可操作。
也可以在发送前自定义端口：payload 启动参数第一个即为端口号。

## 查看内核日志（调试用）

```sh
nc <PS5_IP> 3232
```

## 文件说明

| 文件 | 说明 |
|------|------|
| `main.c` | 源码：弹屏幕通知 + 写 klog |
| `Makefile` | POSIX 构建脚本 |
| `build.ps1` | Windows 构建脚本（PowerShell） |
| `build.cmd` | Windows 双击即编译 |
| `push.cmd` | 走本地代理推送到 GitHub |
| `hello.elf` | 已编译好的 payload |
| `savedata-tool/main.c` | 存档备份 / 恢复工具源码（HTTP 服务 + Web UI + tar） |
| `savedata-tool/build.ps1` | 存档工具的 Windows 构建脚本 |
| `savedata-tool/build.cmd` | 存档工具的双击即编译 |
| `savedata-tool/savedata-tool.elf` | 已编译好的存档工具 payload |

## 备注

- `hello.elf` 是编译产物，为方便直接下载使用，已一并提交。
- 本机 git 直连 GitHub 会被重置，推送时用 `push.cmd`（内部走本机代理 `127.0.0.1:5780`）。
