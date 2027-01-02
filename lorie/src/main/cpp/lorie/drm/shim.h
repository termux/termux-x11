/* Internal interface of liblorie-drm-shim.so, which fakes a KMS device and its input devices for one process */

#pragma once
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

struct real {
	int (*open)(const char *, int, ...);
	int (*openat)(int, const char *, int, ...);
	FILE *(*fopen)(const char *, const char *);
	int (*fstat)(int, struct stat *);
	int (*fstatat)(int, const char *, struct stat *, int);
	int (*faccessat)(int, const char *, int, int);
	DIR *(*opendir)(const char *);
	char *(*realpath)(const char *, char *);
	ssize_t (*readlink)(const char *, char *, size_t);
	int (*ioctl)(int, int, ...);
	void *(*mmap64)(void *, size_t, int, int, int, off64_t);
	int (*close)(int);
};
extern struct real real;

enum dev_kind { DEV_NONE, DEV_CARD, DEV_EVENT };

struct fake_dev {
	const char *node;
	dev_t rdev;
	enum dev_kind kind;
	int index;
};
extern const struct fake_dev fake_devs[];
extern const int n_fake_devs;

extern volatile pid_t shim_bypass_tid;

void shim_log(const char *fmt, ...);
ino_t shim_event_file(int fd);
void shim_event_write(ino_t file, const void *buf, size_t len);
void shim_input_write(int index, const void *buf, size_t len);

int kms_connect(void);
int kms_ioctl(int fd, unsigned long req, void *arg);
void *kms_mmap(void *addr, size_t len, int prot, int flags, off64_t off);
int evdev_ioctl(int index, unsigned long req, void *arg);
void evdev_input(uint32_t index, uint16_t type, uint16_t code, int32_t value);
void udev_hotplug(void);
