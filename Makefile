# Virtual SSD Test Shell - Linux 빌드
#   make            ssd, TestShell 빌드 (build/)
#   make test       회귀 테스트 + FTL 테스트 (기본: NAND 시뮬레이터)
#   SSD_NAND=/dev/mtd0 make test-regression   nandsim 위에서 회귀 테스트
CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -std=c99
BUILD   := build

all: $(BUILD)/ssd $(BUILD)/TestShell

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/ssd: src/ssd.c src/ftl.c src/nand.c src/ftl.h src/nand.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/ssd.c src/ftl.c src/nand.c

$(BUILD)/TestShell: src/TestShell.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/TestShell.c

test: test-regression test-ftl

test-regression: all
	sh tests/test_ssd.sh
	sh tests/test_testshell.sh

test-ftl: all
	sh tests/test_ftl.sh

clean:
	rm -rf $(BUILD)

.PHONY: all test test-regression test-ftl clean
