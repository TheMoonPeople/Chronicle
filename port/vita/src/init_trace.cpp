// Startup tracer for the PS Vita build: newlib's __libc_init_array, replaced so each global
// initializer's index and address go to ux0:data/chronicle/init_trace.txt before it runs. A start
// that hangs before main() then shows which initializer it hung in (match the address against the
// executable with addr2line). Writes go straight through sceIo, opened and closed each time, so
// nothing is lost to buffering when the system freezes.
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <stdint.h>

extern "C" {

extern void (*__preinit_array_start[])(void) __attribute__((weak));
extern void (*__preinit_array_end[])(void) __attribute__((weak));
extern void (*__init_array_start[])(void) __attribute__((weak));
extern void (*__init_array_end[])(void) __attribute__((weak));
void _init(void);

// Progress drawn straight to the screen, which survives a crash that loses file writes:
// dark blue = tracer running, a yellow bar = one step per initializer, green = all done.
static uint32_t *g_fb = nullptr;

static void screen_init() {
    SceUID block = sceKernelAllocMemBlock("init_trace_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                          2 * 1024 * 1024, nullptr);
    if (block < 0 || sceKernelGetMemBlockBase(block, reinterpret_cast<void **>(&g_fb)) < 0) {
        g_fb = nullptr;
        return;
    }
    for (int i = 0; i < 960 * 544; i++) g_fb[i] = 0xFF402000; // ABGR: dark blue
    SceDisplayFrameBuf fb{};
    fb.size = sizeof(fb);
    fb.base = g_fb;
    fb.pitch = 960;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = 960;
    fb.height = 544;
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
}

static void screen_step(unsigned index, unsigned total) {
    if (!g_fb || total == 0) return;
    int x0 = 40 + static_cast<int>(880u * index / total);
    int x1 = 40 + static_cast<int>(880u * (index + 1) / total);
    for (int y = 250; y < 294; y++)
        for (int x = x0; x < x1; x++) g_fb[y * 960 + x] = 0xFF00E0FF; // yellow
}

static void screen_fill(uint32_t color) {
    if (!g_fb) return;
    for (int i = 0; i < 960 * 544; i++) g_fb[i] = color;
}

static const char *kTrace = "ux0:data/chronicle/init_trace.txt";

static void trace_line(const char *prefix, unsigned index, uintptr_t address) {
    char line[64];
    int  n = 0;
    for (const char *p = prefix; *p; p++) line[n++] = *p;
    char digits[12];
    int  d = 0;
    do { digits[d++] = (char)('0' + index % 10); index /= 10; } while (index);
    while (d) line[n++] = digits[--d];
    line[n++] = ' ';
    line[n++] = '0';
    line[n++] = 'x';
    for (int shift = 28; shift >= 0; shift -= 4) line[n++] = "0123456789abcdef"[(address >> shift) & 15];
    line[n++] = '\n';
    SceUID fd = sceIoOpen(kTrace, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, line, n);
        sceIoClose(fd);
    }
}

void __libc_init_array(void) {
    screen_init();
    sceIoMkdir("ux0:data/chronicle", 0777);
    SceUID fd = sceIoOpen(kTrace, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, "init trace start\n", 17);
        sceIoClose(fd);
    }
    unsigned count = static_cast<unsigned>(__preinit_array_end - __preinit_array_start);
    for (unsigned i = 0; i < count; i++) {
        trace_line("preinit ", i, reinterpret_cast<uintptr_t>(__preinit_array_start[i]));
        __preinit_array_start[i]();
    }
    _init();
    count = static_cast<unsigned>(__init_array_end - __init_array_start);
    for (unsigned i = 0; i < count; i++) {
        trace_line("init ", i, reinterpret_cast<uintptr_t>(__init_array_start[i]));
        screen_step(i, count);
        __init_array_start[i]();
    }
    trace_line("init done ", count, 0);
    screen_fill(0xFF00C000); // green
}

} // extern "C"
