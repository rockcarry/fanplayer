AUTOMAKE_OPTIONS = foreign

fanplayerincludedir = $(includedir)/fanplayer
nobase_fanplayerinclude_HEADERS = fanplayer.h
noinst_HEADERS = ffrender.h pktqueue.h recorder.h snapshot.h avudpsrc.h ffrdpsrc.h datarate.h

lib_LTLIBRARIES = libfanplayer.la
libfanplayer_la_SOURCES = ffrender.c pktqueue.c recorder.c snapshot.c avudpsrc.c ffrdpsrc.c datarate.c fanplayer.c third_party/sonic/sonic.c

pkgconfigdir = $(libdir)/pkgconfig
pkgconfig_DATA = fanplayer.pc

bin_PROGRAMS      = fanplayer
fanplayer_SOURCES = testplayer.c
fanplayer_LDADD   = $(top_builddir)/libfanplayer.la
EXTRA_DIST        = res/player.ico fanplayer.rc README.md

if WIN32
# 程序图标资源（libhw vdev-win32.c 里按资源 ID 1 加载）；windres 生成 coff 目标文件后链入 exe
# 注意不要叫 fanplayer.o：libtool 编译 libfanplayer 的 fanplayer.c 时也会产出同名对象
fanplayer_LDADD  += fanplayer_icon.o
# Windows 发布单文件 exe：显式链接静态 .a，避免 ld 优先选中 SDK/工具链里的
# libssl.dll.a / libcrypto.dll.a / libpthread.dll.a 而产生对
# libssl-1_1.dll / libcrypto-1_1.dll / libwinpthread-1.dll 的运行时依赖。
# （libtool 会剥掉 pkg-config 里的 -Wl,-Bstatic 标记，所以不能用 -lssl -lpthread）
# libpthread.dll.a 与 libpthread.a 同在工具链目录，ld 默认优先选 .dll.a；
# 用 -l:libpthread.a 精确指定静态库文件名。
fanplayer_LDADD  += $(libdir)/libssl.a $(libdir)/libcrypto.a -l:libpthread.a
WINDRES = $(CROSS_COMPILE)windres
fanplayer_icon.o: fanplayer.rc res/player.ico
	$(WINDRES) -O coff -i $< -o $@
CLEANFILES = fanplayer_icon.o
endif

if DISABLE_SHARED
# 注意：Linux 上不能加 --static —— 它等价 gcc -static，要求**所有**依赖都有 .a。
# Ubuntu 不提供 libpulse.a / libX11.a，而 libhw.pc 的 Libs 里就带 -lpulse-simple -lpulse，
# 加了必然报 "cannot find -lpulse"（lnxipc 的 x86_64 构建实测）。
# 去掉之后 SDK 里的库仍按 .a 链接（configure 传的是 --disable-shared，libtool 只会挑 .a），
# 只有系统库（pulse / X11 / zlib / glibc）走动态 —— 这些都是目标机本来就有的。
# Windows 保留 --static：mingw 的导入库本身就是 .a，静态链没有这个问题。
if WIN32
fanplayer_LDFLAGS = --static
endif
endif

CFLAGS  += -Os -g -Wall -Werror -funwind-tables -ffunction-sections -fdata-sections
LDFLAGS += -no-undefined

if WIN32
CFLAGS  += -DWIN32 -mwindows
# iphlpapi：avudpsrc.c 用 GetAdaptersAddresses 自动挑组播网卡；ws2_32：socket 那套
LDFLAGS += -lcomdlg32 -liphlpapi -lws2_32 -lgdi32
endif

if LINUX
CFLAGS += -DLINUX
endif

if ENABLE_DEBUG
CFLAGS += -DDEBUG
endif

if WITH_LIBAVDEV
CFLAGS += -DWITH_LIBAVDEV
endif

if WITH_LIBHW
CFLAGS += -DWITH_LIBHW
endif
