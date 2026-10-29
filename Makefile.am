AUTOMAKE_OPTIONS = foreign

fanplayerincludedir = $(includedir)/fanplayer
nobase_fanplayerinclude_HEADERS = fanplayer.h
noinst_HEADERS = ffrender.h pktqueue.h recorder.h snapshot.h avudpsrc.h

lib_LTLIBRARIES = libfanplayer.la
libfanplayer_la_SOURCES = ffrender.c pktqueue.c recorder.c snapshot.c avudpsrc.c fanplayer.c

pkgconfigdir = $(libdir)/pkgconfig
pkgconfig_DATA = fanplayer.pc

bin_PROGRAMS      = fanplayer
fanplayer_SOURCES = testplayer.c
fanplayer_LDADD   = $(top_builddir)/libfanplayer.la
if DISABLE_SHARED
fanplayer_LDFLAGS = --static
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
