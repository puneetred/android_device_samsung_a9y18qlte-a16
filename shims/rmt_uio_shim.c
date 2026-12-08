#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAKE_DIR_MAGIC 0x524d544655494f31ULL

typedef struct {
    uint64_t magic;
    int emitted;
    struct dirent ent;
} FakeUioDir;

static const char* map_uio_path(const char* path) {
    if (!path) return path;
    if (strcmp(path, "/sys/class/uio/uio0/maps/map0/addr") == 0)
        return "/sys/class/rmtfs/qcom_rmtfs_mem1/phys_addr";
    if (strcmp(path, "/sys/class/uio/uio0/maps/map0/size") == 0)
        return "/sys/class/rmtfs/qcom_rmtfs_mem1/size";
    if (strcmp(path, "/dev/uio0") == 0)
        return "/dev/qcom_rmtfs_mem1";
    return path;
}

DIR* opendir(const char* name) {
    if (name && strcmp(name, "/sys/class/uio") == 0) {
        FakeUioDir* fd = (FakeUioDir*)calloc(1, sizeof(FakeUioDir));
        if (!fd) {
            errno = ENOMEM;
            return NULL;
        }
        fd->magic = FAKE_DIR_MAGIC;
        return (DIR*)(void*)fd;
    }
    DIR* (*real_opendir)(const char*) = dlsym(RTLD_NEXT, "opendir");
    return real_opendir(name);
}

struct dirent* readdir(DIR* dirp) {
    FakeUioDir* fd = (FakeUioDir*)(void*)dirp;
    if (fd && ((uintptr_t)fd > 4096) && fd->magic == FAKE_DIR_MAGIC) {
        if (fd->emitted) return NULL;
        fd->emitted = 1;
        memset(&fd->ent, 0, sizeof(fd->ent));
        fd->ent.d_ino = 1;
        fd->ent.d_type = DT_LNK;
        strcpy(fd->ent.d_name, "uio0");
        return &fd->ent;
    }
    struct dirent* (*real_readdir)(DIR*) = dlsym(RTLD_NEXT, "readdir");
    return real_readdir(dirp);
}

int closedir(DIR* dirp) {
    FakeUioDir* fd = (FakeUioDir*)(void*)dirp;
    if (fd && ((uintptr_t)fd > 4096) && fd->magic == FAKE_DIR_MAGIC) {
        fd->magic = 0;
        free(fd);
        return 0;
    }
    int (*real_closedir)(DIR*) = dlsym(RTLD_NEXT, "closedir");
    return real_closedir(dirp);
}

FILE* fopen(const char* path, const char* mode) {
    if (path) {
        if (strcmp(path, "/sys/class/uio/uio0/name") == 0) {
            static const char kName[] = "rmtfs\n";
            return fmemopen((void*)kName, sizeof(kName) - 1, "r");
        }
        if (strcmp(path, "/sys/class/uio/uio0/version") == 0) {
            static const char kVer[] = "1.0\n";
            return fmemopen((void*)kVer, sizeof(kVer) - 1, "r");
        }
    }
    FILE* (*real_fopen)(const char*, const char*) = dlsym(RTLD_NEXT, "fopen");
    return real_fopen(map_uio_path(path), mode);
}

int open(const char* path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    int (*real_open)(const char*, int, ...) = dlsym(RTLD_NEXT, "open");
    return real_open(map_uio_path(path), flags, mode);
}

int open64(const char* path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    int (*real_open64)(const char*, int, ...) = dlsym(RTLD_NEXT, "open64");
    return real_open64(map_uio_path(path), flags, mode);
}

int __open_2(const char* path, int flags) {
    int (*real_open_2)(const char*, int) = dlsym(RTLD_NEXT, "__open_2");
    return real_open_2(map_uio_path(path), flags);
}

int __open64_2(const char* path, int flags) {
    int (*real_open64_2)(const char*, int) = dlsym(RTLD_NEXT, "__open64_2");
    if (!real_open64_2) real_open64_2 = dlsym(RTLD_NEXT, "__open_2");
    return real_open64_2(map_uio_path(path), flags);
}
