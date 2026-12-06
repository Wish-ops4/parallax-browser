/*
 * dlshim.c - libepoxy in the browser title, without shared libraries.
 *
 * WebKit reaches EGL/GL through libepoxy, which dlopen()s libEGL/libGL and
 * dlsym()s entry points. The title has no shared libraries, so it is linked
 * with --wrap=dlopen --wrap=dlsym and these wrappers answer for the GL
 * library names. Other names go to the real dlopen/dlsym.
 *
 * EGL and GL are ANGLE (WebKit's, linked in, with its Vulkan backend on
 * RADV; HANDOVER-radv.md). ANGLE exports only EGL_* and GL_* names, and its
 * eglGetProcAddress answers for every egl* and gl* name
 * (EGL_KHR_get_all_proc_addresses).
 */
#include <stddef.h>
#include <string.h>

void* __real_dlopen(const char* name, int mode);
void* __real_dlsym(void* handle, const char* symbol);

typedef void (*angle_proc_t)(void);
extern angle_proc_t EGL_GetProcAddress(const char* procname);

static char eglHandle, glHandle;

void* __wrap_dlopen(const char* name, int mode)
{
    if (name && strstr(name, "libEGL"))
        return &eglHandle;
    if (name && (strstr(name, "libGL") || strstr(name, "libOpenGL")))
        return &glHandle;
    return __real_dlopen(name, mode);
}

void* __wrap_dlsym(void* handle, const char* symbol)
{
    if (handle != &eglHandle && handle != &glHandle)
        return __real_dlsym(handle, symbol);
    return symbol ? (void*)EGL_GetProcAddress(symbol) : NULL;
}

/* Strong references to the SCE functions the PS5 platform declares weak
 * (PS5Sce.h, weak so the payload links without these stubs). With only weak
 * references the title's imports came out NULL at run time ("pad:
 * libScePad/libSceUserService not linked" at the first launch).
 * sceSystemServiceHideSplashScreen (PS5Renderer.cpp) is imported only
 * through this list, without which libSceSystemService wasn't a needed library and the
 * converter found no stub for the weak import. */
extern int sceUserServiceInitialize(const void*);
extern int sceUserServiceGetInitialUser(int*);
extern int sceUserServiceGetUserName(int, char*, size_t);
extern int scePadInit(void);
extern int scePadOpen(int, int, int, const void*);
extern int scePadClose(int);
extern int scePadReadState(int, void*);
extern int scePadSetVibration(int, const unsigned char*);
extern int scePadSetVibrationMode(int, int);
extern int sceImeDialogInit(const void*, const void*);
extern int sceImeDialogGetStatus(void);
extern int sceImeDialogGetResult(void*);
extern int sceImeDialogTerm(void);
extern int sceImeDialogAbort(void);
extern int sceSystemServiceHideSplashScreen(void);
__attribute__((used)) void* const ps5wk_title_sce_imports[] = {
    (void*)sceUserServiceInitialize, (void*)sceUserServiceGetInitialUser, (void*)sceUserServiceGetUserName,
    (void*)scePadInit, (void*)scePadOpen, (void*)scePadClose, (void*)scePadReadState,
    (void*)scePadSetVibration, (void*)scePadSetVibrationMode,
    (void*)sceImeDialogInit, (void*)sceImeDialogGetStatus, (void*)sceImeDialogGetResult,
    (void*)sceImeDialogTerm, (void*)sceImeDialogAbort, (void*)sceSystemServiceHideSplashScreen,
};

/* bmalloc through the system heap (its "Malloc" environment switch), set
 * before any static initializer allocates: FastMalloc then lands in the
 * direct-memory dheap (titlemem.c), which gives memory back, instead of
 * libpas, which never decommits on PS5 (patch 0006). libpas still starts
 * (its 128 MB compact reservation goes to direct memory through the mmap
 * wrapper). The first title run died in libpas's bootstrap when its
 * mappings still came from flexible memory (2026-10-28). The payloads keep
 * libpas. */
#include <stdlib.h>
__attribute__((constructor(101))) static void ps5wkUseSystemMalloc(void)
{
    setenv("Malloc", "1", 1);
}

/* WebGPU builds only (package.sh adds --wrap=dlclose): Dawn's DynamicLib is
 * linked though no PS5 path opens a library, and libc.a's dlclose needs
 * __dlclose, which a title cannot import (spikes/12-webgpu/p1-dawn-title). */
int __wrap_dlclose(void* handle);
int __wrap_dlclose(void* handle)
{
    (void)handle;
    return 0;
}
