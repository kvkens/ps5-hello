# PS5 自制程序工程
#
# 依赖 ps5-payload-sdk (https://github.com/ps5-payload-dev/sdk)。
# 默认安装在 /opt/ps5-payload-sdk，可通过环境变量覆盖：
#     make PS5_PAYLOAD_SDK=/path/to/sdk
#
# 编译：
#     make          -> 生成 hello.elf
#     make clean    -> 清理

PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk

# 引入 SDK 提供的工具链 (设置 CC、CFLAGS、链接参数等)
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

ELF := hello.elf

all: $(ELF)

$(ELF): main.c
	$(CC) -O2 -Wall -o $@ $^

clean:
	rm -f $(ELF)

.PHONY: all clean
