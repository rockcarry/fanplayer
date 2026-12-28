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
