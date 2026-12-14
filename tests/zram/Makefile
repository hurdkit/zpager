# zpager host unit tests: production zram_core.c with host gcc (no Mach
# headers in host mode; a Mach include here fails the build by design).
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra

SRCS = ../../defpager/zram_core.c ../../zlib/adler32.c ../../zlib/compress.c \
       ../../zlib/crc32.c ../../zlib/deflate.c ../../zlib/inflate.c \
       ../../zlib/inffast.c ../../zlib/inftrees.c ../../zlib/trees.c \
       ../../zlib/uncompr.c ../../zlib/zutil.c \
       ../../lz4/lz4_compress.c ../../lz4/lz4_decompress.c

unit: zram_unit
	./zram_unit

zram_unit: zram_unit.c $(SRCS)
	$(CC) $(CFLAGS) -DZRAM_HOST_TEST -I../../defpager -I../../zlib -I../../lz4 \
	  zram_unit.c $(SRCS) -o $@ -lpthread

clean:
	rm -f zram_unit
