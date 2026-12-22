#!/bin/sh
# Run by Buildroot on the target tree before it makes the image ($1 = the tree).
set -eu
# Where /sbin/wembley-boot mounts the data partition.
mkdir -p "$1/data"
# Host keys live on /data: the root file system is read-only.
rm -rf "$1/etc/dropbear"
ln -s /data/etc/dropbear "$1/etc/dropbear"
# Nothing runs /etc/init.d/rcS (see tools/ramboot/safe-inittab), and wembley-boot starts what a
# unit needs. Remove Buildroot's scripts, so that none looks as if it ran.
rm -f "$1"/etc/init.d/S*
# A debugger helper with the build machine's paths in it.
rm -f "$1"/usr/lib/*-gdb.py
