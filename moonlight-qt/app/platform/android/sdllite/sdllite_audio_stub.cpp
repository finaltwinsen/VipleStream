#include <SDL.h>

// 音訊空殼：AAudio 實作留待 P2，P0 一律回傳失敗並設定錯誤訊息
namespace {
constexpr const char* kAudioNotImpl = "audio not implemented on Quest yet";
}

extern "C" {

int SDLCALL SDL_GetNumAudioDrivers(void) {
    SDL_SetError("%s", kAudioNotImpl);
    return 0;
}

const char* SDLCALL SDL_GetAudioDriver(int /*index*/) {
    SDL_SetError("%s", kAudioNotImpl);
    return nullptr;
}

int SDLCALL SDL_AudioInit(const char* /*driver_name*/) {
    return SDL_SetError("%s", kAudioNotImpl);
}

void SDLCALL SDL_AudioQuit(void) {
    SDL_SetError("%s", kAudioNotImpl);
}

const char* SDLCALL SDL_GetCurrentAudioDriver(void) {
    SDL_SetError("%s", kAudioNotImpl);
    return nullptr;
}

int SDLCALL SDL_OpenAudio(SDL_AudioSpec* /*desired*/, SDL_AudioSpec* /*obtained*/) {
    return SDL_SetError("%s", kAudioNotImpl);
}

int SDLCALL SDL_GetNumAudioDevices(int /*iscapture*/) {
    SDL_SetError("%s", kAudioNotImpl);
    return 0;
}

const char* SDLCALL SDL_GetAudioDeviceName(int /*index*/, int /*iscapture*/) {
    SDL_SetError("%s", kAudioNotImpl);
    return nullptr;
}

int SDLCALL SDL_GetAudioDeviceSpec(int /*index*/, int /*iscapture*/, SDL_AudioSpec* /*spec*/) {
    return SDL_SetError("%s", kAudioNotImpl);
}

int SDLCALL SDL_GetDefaultAudioInfo(char** name, SDL_AudioSpec* /*spec*/, int /*iscapture*/) {
    if (name) {
        *name = nullptr;
    }
    return SDL_SetError("%s", kAudioNotImpl);
}

SDL_AudioDeviceID SDLCALL SDL_OpenAudioDevice(const char* /*device*/, int /*iscapture*/,
                                              const SDL_AudioSpec* /*desired*/, SDL_AudioSpec* /*obtained*/,
                                              int /*allowed_changes*/) {
    SDL_SetError("%s", kAudioNotImpl);
    return 0;
}

SDL_AudioStatus SDLCALL SDL_GetAudioStatus(void) {
    SDL_SetError("%s", kAudioNotImpl);
    return SDL_AUDIO_STOPPED;
}

SDL_AudioStatus SDLCALL SDL_GetAudioDeviceStatus(SDL_AudioDeviceID /*dev*/) {
    SDL_SetError("%s", kAudioNotImpl);
    return SDL_AUDIO_STOPPED;
}

void SDLCALL SDL_PauseAudio(int /*pause_on*/) {
    SDL_SetError("%s", kAudioNotImpl);
}

void SDLCALL SDL_PauseAudioDevice(SDL_AudioDeviceID /*dev*/, int /*pause_on*/) {
    SDL_SetError("%s", kAudioNotImpl);
}

void SDLCALL SDL_LockAudio(void) {
    SDL_SetError("%s", kAudioNotImpl);
}

void SDLCALL SDL_LockAudioDevice(SDL_AudioDeviceID /*dev*/) {
    SDL_SetError("%s", kAudioNotImpl);
}

void SDLCALL SDL_UnlockAudio(void) {
    SDL_SetError("%s", kAudioNotImpl);
}

void SDLCALL SDL_UnlockAudioDevice(SDL_AudioDeviceID /*dev*/) {
    SDL_SetError("%s", kAudioNotImpl);
}

void SDLCALL SDL_CloseAudio(void) {
    SDL_SetError("%s", kAudioNotImpl);
}

void SDLCALL SDL_CloseAudioDevice(SDL_AudioDeviceID /*dev*/) {
    SDL_SetError("%s", kAudioNotImpl);
}

int SDLCALL SDL_QueueAudio(SDL_AudioDeviceID /*dev*/, const void* /*data*/, Uint32 /*len*/) {
    return SDL_SetError("%s", kAudioNotImpl);
}

Uint32 SDLCALL SDL_DequeueAudio(SDL_AudioDeviceID /*dev*/, void* /*data*/, Uint32 /*len*/) {
    SDL_SetError("%s", kAudioNotImpl);
    return 0;
}

Uint32 SDLCALL SDL_GetQueuedAudioSize(SDL_AudioDeviceID /*dev*/) {
    SDL_SetError("%s", kAudioNotImpl);
    return 0;
}

void SDLCALL SDL_ClearQueuedAudio(SDL_AudioDeviceID /*dev*/) {
    SDL_SetError("%s", kAudioNotImpl);
}

} // extern "C"
