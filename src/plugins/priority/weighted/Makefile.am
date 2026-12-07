# Makefile for priority/weighted plugin

AUTOMAKE_OPTIONS = foreign

PLUGIN_FLAGS = -module -avoid-version --export-dynamic

AM_CPPFLAGS = -DSLURM_PLUGIN_DEBUG -I$(top_srcdir)

pkglib_LTLIBRARIES = priority_weighted.la

priority_weighted_la_SOURCES = priority_weighted.c fair_tree.c billing_weights.c \
	fair_tree.h priority_weighted.h billing_weights.h

priority_weighted_la_LDFLAGS = $(PLUGIN_FLAGS)
