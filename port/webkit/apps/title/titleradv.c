/*
 * titleradv.c - what RADV (the Vulkan driver under WebGPU; spikes/12-webgpu)
 * needs from the title beyond the SDK's libraries. Linked in WebGPU builds
 * only (package.sh).
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/types.h>

/* compiler-rt's __cpu_model, which __builtin_cpu_supports() reads: addrlib's
 * swizzler asks for "avx2", and nothing else in RADV asks for anything. The
 * title links no compiler-rt builtins. The console's CPU is always a Zen 2,
 * which has AVX2 (bit 10 of the first feature word, FEATURE_AVX2). */
struct {
    unsigned vendor, type, subtype, features[1];
} __cpu_model = { 2 /* VENDOR_AMD */, 0, 0, { 1u << 10 } };
unsigned __cpu_features2[3];

/* Mesa's on-disk shader cache sizes its index file with this. libc.a's is a
 * raw syscall (not allowed in a title, and package.sh takes syscalls.o out);
 * failing makes the cache fall back to its in-memory form. */
int posix_fallocate(int fd, off_t offset, off_t len)
{
    (void)fd;
    (void)offset;
    (void)len;
    return ENOSYS;
}

/* Mesa's u_memstream (RADV's hang reports and debug dumps, ACO's
 * diagnostics). The SDK's libc declares open_memstream but has no
 * open_memstream, funopen, fopencookie or fmemopen. ps5-opengl had the same
 * failing version (src/platform/ps5_mesa_shims.c), so RADV has never had a
 * memory stream here: its callers check for the failure and skip the dump. */
FILE* open_memstream(char** buffer, size_t* size)
{
    if (buffer)
        *buffer = NULL;
    if (size)
        *size = 0;
    errno = ENOSYS;
    return NULL;
}

/* ANGLE's Vulkan loader hook (ANGLE patch "ps5-static-vulkan-lookup", from
 * spikes/15-radv-only): RADV is linked in, so ANGLE takes the driver's
 * vkGetInstanceProcAddr instead of dlopen()ing a loader. */
void* vk_icdGetInstanceProcAddr(void* instance, const char* name);
void* angle_ps5_vk_get_instance_proc_addr(void)
{
    return (void*)&vk_icdGetInstanceProcAddr;
}
