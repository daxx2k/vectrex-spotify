PKGS = wpe-webkit-2.0 wpebackend-fdo-1.0 gio-2.0
CFLAGS ?= -O2
ARMFLAGS = -march=armv6 -mfpu=vfp -mfloat-abi=hard -marm

all: vxweb probe-test.html

vxweb: vxweb.c
	$(CC) $(CFLAGS) $(ARMFLAGS) $(shell pkg-config --cflags $(PKGS)) $< -o $@ $(shell pkg-config --libs $(PKGS))

probe-test.html: probe.html fixtures.py
	python3 fixtures.py

.PHONY: all
