# Standalone WebDAV build fragment (included by Makefile via `-include webdav.mk`)
# Keeping all new object declarations here minimizes merge conflicts on upstream rebase.

WEBDAV_CORE_SRCS := \
	core/src/services/WebDavClient.cpp \
	core/src/services/NetworkStorageWebDav.cpp

WEBDAV_MEDIA_SRCS := \
	media/src/evo_webdav_io.c

CORE_SRCS += $(WEBDAV_CORE_SRCS)
CORE_OBJS += $(WEBDAV_CORE_SRCS:.cpp=.o)
MEDIA_SRCS += $(WEBDAV_MEDIA_SRCS)
MEDIA_OBJS += $(WEBDAV_MEDIA_SRCS:.c=.o)
