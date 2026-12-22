include $(top_srcdir)/build/modmake.rulesam
MODNAME=mod_ivcore

mod_LTLIBRARIES = mod_ivcore.la
mod_ivcore_la_SOURCES = mod_ivcore.c ivp_transport.c ivp_hdlc.c ivp_dpi.c
mod_ivcore_la_CFLAGS = $(AM_CFLAGS)
mod_ivcore_la_CPPFLAGS = -I. $(AM_CPPFLAGS)
mod_ivcore_la_LIBADD = $(switch_builddir)/libfreeswitch.la
mod_ivcore_la_LDFLAGS = -avoid-version -module -no-undefined -shared
