// This file contains the private implementation of the open() hook
// which must be in a separate compilation unit due to fcntl.h doing
// unwanted redirection of open() to open64().

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "SDL_compat.h"
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <pthread.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

// __OPEN_NEEDS_MODE is a glibc-ism, so define it ourselves for other libc
#ifndef __OPEN_NEEDS_MODE
#ifdef __O_TMPFILE
# define __OPEN_NEEDS_MODE(oflag) \
  (((oflag) & O_CREAT) != 0 || ((oflag) & __O_TMPFILE) == __O_TMPFILE)
#else
# define __OPEN_NEEDS_MODE(oflag) (((oflag) & O_CREAT) != 0)
#endif
#endif

#if SDL_VERSION_ATLEAST(2, 0, 15)

extern int g_QtDrmMasterFd;
extern struct stat g_DrmMasterStat;
extern pthread_mutex_t g_DrmStateLock;
extern bool g_DisableDrmHooks;

#define MAX_SDL_FD_COUNT 8
// §REVIEW-1215 R053：未使用槽位是 -1（原本預設 0 會被 close(0) 誤認成有效 fd）
int g_SdlDrmMasterFds[MAX_SDL_FD_COUNT] = {-1, -1, -1, -1, -1, -1, -1, -1};
int g_SdlDrmMasterFdCount = 0;
pthread_mutex_t g_FdTableLock = PTHREAD_MUTEX_INITIALIZER;

// Caller must hold g_FdTableLock
int getSdlFdEntryIndex(bool unused)
{
    for (int i = 0; i < MAX_SDL_FD_COUNT; i++) {
        // §REVIEW-1215 R053：-1 代表未使用，fd 0 是合法 fd
        if (unused && g_SdlDrmMasterFds[i] < 0) {
            return i;
        }
        else if (!unused && g_SdlDrmMasterFds[i] >= 0) {
            return i;
        }
    }

    return -1;
}

// Returns true if the final SDL FD was removed
bool removeSdlFd(int fd)
{
    pthread_mutex_lock(&g_FdTableLock);
    if (g_SdlDrmMasterFdCount != 0) {
        // Clear the entry for this fd from the table
        for (int i = 0; i < MAX_SDL_FD_COUNT; i++) {
            // §REVIEW-1215 R053：只比對已配置槽位，close(0) 不可命中未使用項
            if (g_SdlDrmMasterFds[i] >= 0 && fd == g_SdlDrmMasterFds[i]) {
                g_SdlDrmMasterFds[i] = -1;
                g_SdlDrmMasterFdCount--;
                break;
            }
        }

        if (g_SdlDrmMasterFdCount == 0) {
            pthread_mutex_unlock(&g_FdTableLock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_FdTableLock);
    return false;
}

// Returns the previous master FD or -1 if none
int takeMasterFromSdlFd()
{
    int fd = -1;

    // Since all SDL FDs are actually dups of each other
    // we can take master from any one of them.
    // §REVIEW-1215 R053：持鎖直到 drmDropMaster 完成，避免中途被 close() 關閉並重用 fd
    pthread_mutex_lock(&g_FdTableLock);
    int fdIndex = getSdlFdEntryIndex(false);
    if (fdIndex != -1) {
        fd = g_SdlDrmMasterFds[fdIndex];
        if (fd >= 0 && drmDropMaster(fd) == 0) {
            pthread_mutex_unlock(&g_FdTableLock);
            return fd;
        }
    }
    pthread_mutex_unlock(&g_FdTableLock);
    return -1;
}

int openHook(typeof(open) *real_open, typeof(close) *real_close, const char *pathname, int flags, va_list va)
{
    int fd;
    mode_t mode;

    // Call the real thing to do the open operation
    if (__OPEN_NEEDS_MODE(flags)) {
        mode = va_arg(va, mode_t);
        fd = real_open(pathname, flags, mode);
    }
    else {
        mode = 0;
        fd = real_open(pathname, flags);
    }

    if (g_DisableDrmHooks) {
        return fd;
    }

    // §REVIEW-1215 R053：在 g_DrmStateLock 內取 master fd 與 stat 快照，避免和 Qt 端更新競賽
    int qtMasterFd;
    struct stat masterStat;
    pthread_mutex_lock(&g_DrmStateLock);
    qtMasterFd = g_QtDrmMasterFd;
    masterStat = g_DrmMasterStat;
    pthread_mutex_unlock(&g_DrmStateLock);

    // If the file was successfully opened and we have a DRM master FD,
    // check if the FD we just opened is a DRM device.
    if (fd >= 0 && qtMasterFd != -1) {
        if (strncmp(pathname, "/dev/dri/card", 13) == 0) {
            // It's a DRM device, but is it _our_ DRM device?
            struct stat fdstat;

            fstat(fd, &fdstat);
            if (masterStat.st_dev == fdstat.st_dev &&
                    masterStat.st_ino == fdstat.st_ino) {
                int freeFdIndex;
                int allocatedFdIndex;

                // It is our device. Time to do the magic!
                pthread_mutex_lock(&g_FdTableLock);

                // Get a free index for us to put the new entry
                freeFdIndex = getSdlFdEntryIndex(true);
                if (freeFdIndex < 0) {
                    pthread_mutex_unlock(&g_FdTableLock);
                    SDL_assert(freeFdIndex >= 0);
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                 "No unused SDL FD table entries!");
                    // Hope for the best
                    return fd;
                }

                // Check if we have an allocated entry already
                allocatedFdIndex = getSdlFdEntryIndex(false);
                if (allocatedFdIndex >= 0) {
                    // Close fd that we opened earlier (skipping our close() hook)
                    real_close(fd);

                    // dup() an existing FD into the unused slot
                    // §REVIEW-1104：dup 不會沿用 O_CLOEXEC，子行程會繼承這份 DRM master fd
                    if (flags & O_CLOEXEC) {
                        fd = fcntl(g_SdlDrmMasterFds[allocatedFdIndex], F_DUPFD_CLOEXEC, 0);
                    }
                    else {
                        fd = dup(g_SdlDrmMasterFds[allocatedFdIndex]);
                    }
                }
                else {
                    // Drop master on Qt's FD so we can pick it up for SDL.
                    if (drmDropMaster(qtMasterFd) < 0) {
                        pthread_mutex_unlock(&g_FdTableLock);
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                     "Failed to drop master on Qt DRM FD: %d",
                                     errno);
                        // Hope for the best
                        return fd;
                    }

                    // Close fd that we opened earlier (skipping our close() hook)
                    real_close(fd);

                    // We are not allowed to call drmSetMaster() without CAP_SYS_ADMIN,
                    // but since we just dropped the master, we can become master by
                    // simply creating a new FD. Let's do it.
                    if (__OPEN_NEEDS_MODE(flags)) {
                        fd = real_open(pathname, flags, mode);
                    }
                    else {
                        fd = real_open(pathname, flags);
                    }
                    // §REVIEW-1104：第二次 open 失敗時 master 已從 Qt 拿掉，要還回去，否則兩邊都不是 master
                    if (fd < 0) {
                        int savedErrno = errno;
                        if (drmSetMaster(qtMasterFd) < 0) {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                         "Failed to restore master to Qt DRM FD: %d",
                                         errno);
                        }
                        errno = savedErrno;
                    }
                }

                if (fd >= 0) {
                    // Start with DRM master on the new FD
                    // §REVIEW-1104：重新 open 後設不成 master 就不記進表，關掉該 fd 並把 master 還給 Qt
                    if (drmSetMaster(fd) < 0 && allocatedFdIndex < 0) {
                        int savedErrno = errno;
                        real_close(fd);
                        fd = -1;
                        if (drmSetMaster(qtMasterFd) < 0) {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                         "Failed to restore master to Qt DRM FD: %d",
                                         errno);
                        }
                        errno = savedErrno;
                    }
                    else {
                        // Insert the FD into the table
                        g_SdlDrmMasterFds[freeFdIndex] = fd;
                        g_SdlDrmMasterFdCount++;
                    }
                }

                pthread_mutex_unlock(&g_FdTableLock);
            }
        }
    }

    return fd;
}
#endif
