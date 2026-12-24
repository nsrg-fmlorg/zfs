# GNU make.  Needs libfuse 3.14 or newer, OpenSSL 3 and Linux.

CC ?=		cc
OPT ?=		-O2 -g
WARN =		-std=c11 -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes \
		-Wmissing-prototypes -Wpointer-arith -Wwrite-strings \
		-Wcast-qual -Wformat=2 -Wvla -Wundef
CPPFLAGS +=	-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
HARDEN ?=	-D_FORTIFY_SOURCE=3 -fstack-protector-strong -fPIE
FUSE_CFLAGS :=	$(patsubst -I%,-isystem %,$(shell pkg-config --cflags fuse3))
CFLAGS =	$(OPT) $(HARDEN) $(WARN) $(CPPFLAGS) $(FUSE_CFLAGS) $(EXTRA)
LDLIBS =	-lssl -lcrypto -lpthread
FUSE_LIBS =	$(shell pkg-config --libs fuse3)
O ?=		obj

PROGS =		zsod zcachefs zscalefs
zsod =		zsod origin guard member zso
zcachefs =	zcachefs store zso
zscalefs =	zscalefs cluster fsck zso
zfuzz =		zfuzz zso

all: $(PROGS:%=$(O)/%)

$(O)/%.o: %.c $(wildcard *.h)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -c -o $@ $<

$(O)/zfuzz.o: tests/zfuzz.c $(wildcard *.h)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -I. -c -o $@ $<

$(O)/zsod: $(zsod:%=$(O)/%.o)
	$(CC) $(CFLAGS) -pie -o $@ $^ $(LDLIBS)
$(O)/zfuzz: $(zfuzz:%=$(O)/%.o)
	$(CC) $(CFLAGS) -pie -o $@ $^ $(LDLIBS)
$(O)/zcachefs: $(zcachefs:%=$(O)/%.o)
	$(CC) $(CFLAGS) -pie -o $@ $^ $(LDLIBS) $(FUSE_LIBS)
$(O)/zscalefs: $(zscalefs:%=$(O)/%.o)
	$(CC) $(CFLAGS) -pie -o $@ $^ $(LDLIBS) $(FUSE_LIBS)

# With sanitizers, and with the ways to break a rule that the tests use.
test-build:
	$(MAKE) O=obj-test OPT="-O1 -g" HARDEN="-fPIE" \
	    EXTRA="-DZSO_TEST_HOOKS -fsanitize=address,undefined \
	    -fno-sanitize-recover=undefined -fno-omit-frame-pointer" \
	    all obj-test/zfuzz

clean:
	rm -rf obj obj-test

.PHONY: all clean test-build
