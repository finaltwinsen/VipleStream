// This file contains hooks for several functions that allow
// Qt and SDL to more or less share DRM master ownership.
//
// This technique requires Linux v5.8 or later, or for Moonlight
// to run as root (with CAP_SYS_ADMIN). Prior to Linux v5.8,
// DRM_IOCTL_DROP_MASTER required CAP_SYS_ADMIN, which prevents
// our trick from working (without root, that is).
//
// The specific kernel change required to run without root is:
// https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/commit/?id=45bc3d26c95a8fc63a7d8668ca9e57ef0883351c

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

// NOTE: This file MUST NOT include fcntl.h due to open() -> open64()
// redirection that happens when _FILE_OFFSET_BITS=64!
// See masterhook_internal.c for details.

#include "SDL_compat.h"
#include <dlfcn.h>
#include <unistd.h>
#include <errno.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <pthread.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

// Used to turn off the hooks when Qt is not using EGLFS
bool g_DisableDrmHooks = false;

// We require SDL 2.0.15+ to hook because it supports sharing
// the DRM FD with our code. This avoids having multiple DRM FDs
// in flight at the same time which would significantly complicate
// the logic here because we'd need to figure out exactly which FD
// should be the master at any given time. With the position of our
// hooks, that is definitely not trivial.
#if SDL_VERSION_ATLEAST(2, 0, 15)

// We don't include fcntl.h, so we have to define this ourselves
typedef int (*fn_open_t)(const char *pathname, int flags, ...);

// Pointers to the real implementations of these libdrm functions
static pthread_once_t s_InitDrmFunctions = PTHREAD_ONCE_INIT;
static typeof(drmModeSetCrtc)* fn_drmModeSetCrtc;
static typeof(drmModePageFlip)* fn_drmModePageFlip;
static typeof(drmModeAtomicCommit)* fn_drmModeAtomicCommit;

static void lookupRealDrmFunctions() {
    fn_drmModeSetCrtc = dlsym(RTLD_NEXT, "drmModeSetCrtc");
    fn_drmModePageFlip = dlsym(RTLD_NEXT, "drmModePageFlip");
    fn_drmModeAtomicCommit = dlsym(RTLD_NEXT, "drmModeAtomicCommit");
}

// Pointers to the real implementations of these libc functions
static pthread_once_t s_InitLibCFunctions = PTHREAD_ONCE_INIT;
static fn_open_t fn_open;
static fn_open_t fn_open64;
static typeof(close) *fn_close;

static void lookupRealLibCFunctions() {
    fn_open = (fn_open_t)dlsym(RTLD_NEXT, "open");
    fn_open64 = (fn_open_t)dlsym(RTLD_NEXT, "open64");
    fn_close = dlsym(RTLD_NEXT, "close");
}

// Qt's DRM master FD grabbed by our hook
int g_QtDrmMasterFd = -1;
struct stat g_DrmMasterStat;
// §REVIEW-1215 R053：Qt 設定 CRTC 與 SDL close() 還原會並行讀寫這組快照，統一由這把鎖保護
pthread_mutex_t g_DrmStateLock = PTHREAD_MUTEX_INITIALIZER;

// Last CRTC state for us to restore later
drmModeCrtcPtr g_QtCrtcState;
uint32_t* g_QtCrtcConnectors;
int g_QtCrtcConnectorCount;

bool removeSdlFd(int fd);
int takeMasterFromSdlFd(void);

int drmIsMaster(int fd)
{
    // Detect master by attempting something that requires master.
    // This method is available in Mesa DRM since Feb 2019.
    return drmAuthMagic(fd, 0) != -EACCES;
}

// This hook will handle legacy DRM rendering
int drmModeSetCrtc(int fd, uint32_t crtcId, uint32_t bufferId,
                   uint32_t x, uint32_t y, uint32_t *connectors, int count,
                   drmModeModeInfoPtr mode)
{
    // Lookup the real libdrm function pointers if we haven't yet
    pthread_once(&s_InitDrmFunctions, lookupRealDrmFunctions);

    if (g_DisableDrmHooks) {
        return fn_drmModeSetCrtc(fd, crtcId, bufferId, x, y, connectors, count, mode);
    }

    // §REVIEW-1215 R053：與 close() 的還原共用鎖，避免釋放／替換快照時被另一執行緒讀走
    pthread_mutex_lock(&g_DrmStateLock);

    // Grab the first DRM Master FD that makes it in here. This will be the Qt
    // EGLFS backend's DRM FD, on which we will call drmDropMaster() later.
    if (g_QtDrmMasterFd == -1 && drmIsMaster(fd)) {
        g_QtDrmMasterFd = fd;
        fstat(g_QtDrmMasterFd, &g_DrmMasterStat);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Captured Qt EGLFS DRM master fd (legacy): %d",
                    g_QtDrmMasterFd);
    }

    // Call into the real thing
    int err = fn_drmModeSetCrtc(fd, crtcId, bufferId, x, y, connectors, count, mode);
    if (err == 0 && fd == g_QtDrmMasterFd) {
        // Free old CRTC state (if any)
        if (g_QtCrtcState) {
            drmModeFreeCrtc(g_QtCrtcState);
        }
        if (g_QtCrtcConnectors) {
            free(g_QtCrtcConnectors);
        }

        // Store the CRTC configuration so we can restore it later
        g_QtCrtcState = drmModeGetCrtc(fd, crtcId);
        g_QtCrtcConnectors = calloc(count, sizeof(*g_QtCrtcConnectors));
        if (count > 0 && g_QtCrtcConnectors == NULL) {
            // §REVIEW-1215 SV-R053：配置失敗時不可 memcpy 進 NULL；整份快照作廢（close() 的還原以 g_QtCrtcState 是否為 NULL 把關）
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to allocate the CRTC connector snapshot");
            if (g_QtCrtcState) {
                drmModeFreeCrtc(g_QtCrtcState);
                g_QtCrtcState = NULL;
            }
            g_QtCrtcConnectorCount = 0;
        }
        else {
            memcpy(g_QtCrtcConnectors, connectors, count * sizeof(*connectors));
            g_QtCrtcConnectorCount = count;
        }
    }
    pthread_mutex_unlock(&g_DrmStateLock);
    return err;
}

// This hook will temporarily retake DRM master to allow Qt to render while SDL has a DRM FD open
int drmModePageFlip(int fd, uint32_t crtc_id, uint32_t fb_id, uint32_t flags, void *user_data)
{
    // Lookup the real libdrm function pointers if we haven't yet
    pthread_once(&s_InitDrmFunctions, lookupRealDrmFunctions);

    // Call into the real thing
    int err = fn_drmModePageFlip(fd, crtc_id, fb_id, flags, user_data);
    if (!g_DisableDrmHooks && err == -EACCES) {
        // §REVIEW-1215 R053：整個取回／歸還 master 的流程與 close() 還原序列化
        pthread_mutex_lock(&g_DrmStateLock);
        if (fd == g_QtDrmMasterFd) {
            // If SDL took master from us, try to grab it back temporarily
            int oldMasterFd = takeMasterFromSdlFd();
            drmSetMaster(fd);
            err = fn_drmModePageFlip(fd, crtc_id, fb_id, flags, user_data);
            drmDropMaster(fd);
            if (oldMasterFd != -1) {
                drmSetMaster(oldMasterFd);
            }
        }
        pthread_mutex_unlock(&g_DrmStateLock);
    }
    return err;
}

// This hook will handle atomic DRM rendering
int drmModeAtomicCommit(int fd, drmModeAtomicReqPtr req,
                        uint32_t flags, void *user_data)
{
    // Lookup the real libdrm function pointers if we haven't yet
    pthread_once(&s_InitDrmFunctions, lookupRealDrmFunctions);

    if (g_DisableDrmHooks) {
        return fn_drmModeAtomicCommit(fd, req, flags, user_data);
    }

    // §REVIEW-1215 R053：抓取 master fd 與快照時與 close()／drmModeSetCrtc() 共用鎖
    pthread_mutex_lock(&g_DrmStateLock);
    // Grab the first DRM Master FD that makes it in here. This will be the Qt
    // EGLFS backend's DRM FD, on which we will call drmDropMaster() later.
    if (g_QtDrmMasterFd == -1 && drmIsMaster(fd)) {
        g_QtDrmMasterFd = fd;
        fstat(g_QtDrmMasterFd, &g_DrmMasterStat);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Captured Qt EGLFS DRM master fd (atomic): %d",
                    g_QtDrmMasterFd);
    }
    pthread_mutex_unlock(&g_DrmStateLock);

    // Call into the real thing
    int err = fn_drmModeAtomicCommit(fd, req, flags, user_data);
    if (err == -EACCES) {
        pthread_mutex_lock(&g_DrmStateLock);
        if (fd == g_QtDrmMasterFd) {
            // If SDL took master from us, try to grab it back temporarily
            int oldMasterFd = takeMasterFromSdlFd();
            drmSetMaster(fd);
            err = fn_drmModeAtomicCommit(fd, req, flags, user_data);
            drmDropMaster(fd);
            if (oldMasterFd != -1) {
                drmSetMaster(oldMasterFd);
            }
        }
        pthread_mutex_unlock(&g_DrmStateLock);
    }
    return err;
}

// This hook will handle SDL's open() on the DRM device. We just need to
// hook this variant of open(), since that's what SDL uses. When we see
// the open a FD for the same card as the Qt DRM master FD, we'll drop
// master on the Qt FD to allow the new FD to have master.
int openHook(fn_open_t real_open, typeof(close) *real_close, const char *pathname, int flags, va_list va);

int open(const char *pathname, int flags, ...)
{
    // Lookup the real libc functions if we haven't yet
    pthread_once(&s_InitLibCFunctions, lookupRealLibCFunctions);

    va_list va;
    va_start(va, flags);
    int fd = openHook(fn_open, fn_close, pathname, flags, va);
    va_end(va);
    return fd;
}

int open64(const char *pathname, int flags, ...)
{
    // Lookup the real libc functions if we haven't yet
    pthread_once(&s_InitLibCFunctions, lookupRealLibCFunctions);

    va_list va;
    va_start(va, flags);
    int fd = openHook(fn_open64, fn_close, pathname, flags, va);
    va_end(va);
    return fd;
}

// Our close() hook handles restoring DRM master to the Qt FD
// after SDL closes its DRM FD.
int close(int fd)
{
    // Lookup the real libc functions if we haven't yet
    pthread_once(&s_InitLibCFunctions, lookupRealLibCFunctions);

    if (g_DisableDrmHooks) {
        return fn_close(fd);
    }

    // Remove this entry from the SDL FD table
    bool lastSdlFd = removeSdlFd(fd);

    // Call the real thing
    int ret = fn_close(fd);

    // If we closed the last SDL FD, restore master to the Qt FD
    // §REVIEW-1104：Linux 上 DRM fd 的 close 就算回非 0，fd 也已經關掉，仍要還原 master 與 CRTC
    if (lastSdlFd) {
        // §REVIEW-1215 R053：持有快照鎖完成還原，避免與 Qt 執行緒的 drmModeSetCrtc 並行釋放
        pthread_mutex_lock(&g_DrmStateLock);
        if (drmSetMaster(g_QtDrmMasterFd) < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to restore master to Qt DRM FD: %d",
                         errno);
        }

        // Reset the CRTC state to how Qt configured it
        if (g_QtCrtcState) {
            SDL_assert(fn_drmModeSetCrtc != NULL);
            int err = fn_drmModeSetCrtc(g_QtDrmMasterFd,
                                        g_QtCrtcState->crtc_id,
                                        g_QtCrtcState->buffer_id,
                                        g_QtCrtcState->x,
                                        g_QtCrtcState->y,
                                        g_QtCrtcConnectors,
                                        g_QtCrtcConnectorCount,
                                        g_QtCrtcState->mode_valid ?
                                              &g_QtCrtcState->mode : NULL);
            if (err < 0) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Failed to restore CRTC state to Qt DRM FD: %d",
                             errno);
            }
        }
        pthread_mutex_unlock(&g_DrmStateLock);
    }

    return ret;
}

#endif
