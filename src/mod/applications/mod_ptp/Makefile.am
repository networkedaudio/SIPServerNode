include $(top_srcdir)/build/modmake.rulesam
MODNAME=mod_ptp
mod_LTLIBRARIES = mod_ptp.la
mod_ptp_la_SOURCES = mod_ptp.c ptp_management.c ptp_management.h
mod_ptp_la_CFLAGS = $(AM_CFLAGS)
mod_ptp_la_LIBADD = $(switch_builddir)/libfreeswitch.la
mod_ptp_la_LDFLAGS = -avoid-version -module -no-undefined -shared
EXTRA_DIST = conf/ptp.conf.xml README.md mod_ptp.2017.vcxproj
check_PROGRAMS = test_ptp_management
TESTS = test_ptp_management
test_ptp_management_SOURCES = test_ptp_management.c ptp_management.c ptp_management.h
