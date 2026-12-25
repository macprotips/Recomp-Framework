// Win32 fibers for 32-bit guests, adapted from the 64-bit runtime's fiber.c. A fiber owns a CPU and a native stack for
// translated code's C frames; SwitchToFiber swaps both and moves the thread's TEB to the fiber about to run.
//
// The guest's fiber is a 16-byte block: FiberData, which GetFiberData reads inline, then the host Fiber pointer.
#include "rt32.h"
#include <sys/mman.h>
#include <pthread.h>

#define TEB_EXCEPTION_LIST 0x00
#define TEB_STACK_BASE 0x04
#define TEB_STACK_LIMIT 0x08
#define TEB_FIBER_DATA 0x10   // NtTib.FiberData: the current fiber
#define GUEST_FIBER_SIZE 16
#define GUEST_FIBER_HOST 8   // host Fiber * (64 bits)
#define MIN_GUEST_STACK (256u << 10)
#define NATIVE_STACK_SIZE (8u << 20)   // translated code's C frames are bigger than the guest's
#define NATIVE_GUARD 0x4000

typedef struct Fiber {
    uint32_t guest;   // the guest block
    uint32_t exception_list;   // fs:[0] while it isn't running
    uintptr_t host_sp;   // saved native stack pointer
    void *host_stack;   // mapping, guard page included (NULL for a converted thread)
    size_t host_size;
    uint32_t start;   // guest start routine (CreateFiber)
    CPU *cpu;
    int own_cpu;
} Fiber;

static __thread Fiber *current_fiber;

static Fiber *fiber_of(uint32_t guest) {
    if (!guest)
        return NULL;
    return (Fiber *)(uintptr_t)rd64(guest + GUEST_FIBER_HOST);
}
static uint32_t fiber_guest_block(Fiber *fiber, uint32_t data) {
    fiber->guest = gcalloc(1, GUEST_FIBER_SIZE);
    wr32(fiber->guest, data);
    wr64(fiber->guest + GUEST_FIBER_HOST, (uint64_t)(uintptr_t)fiber);
    return fiber->guest;
}

// swap_ctx's frame on a native stack: the callee-saved registers, x29 and x30 at these offsets
#define SWAP_FRAME_SIZE 176
#define SWAP_FRAME_X29 80
#define SWAP_FRAME_X30 88
// saves the callee-saved registers and sp on this native stack, then resumes the one at new_sp
__attribute__((naked)) static void swap_ctx(uintptr_t *save_sp, uintptr_t new_sp) {
    __asm__ volatile("sub sp, sp, #176\n"
                     "stp x19, x20, [sp, #0]\n"
                     "stp x21, x22, [sp, #16]\n"
                     "stp x23, x24, [sp, #32]\n"
                     "stp x25, x26, [sp, #48]\n"
                     "stp x27, x28, [sp, #64]\n"
                     "stp x29, x30, [sp, #80]\n"
                     "stp d8, d9, [sp, #96]\n"
                     "stp d10, d11, [sp, #112]\n"
                     "stp d12, d13, [sp, #128]\n"
                     "stp d14, d15, [sp, #144]\n"
                     "mov x9, sp\n"
                     "str x9, [x0]\n"
                     "mov sp, x1\n"
                     "ldp x19, x20, [sp, #0]\n"
                     "ldp x21, x22, [sp, #16]\n"
                     "ldp x23, x24, [sp, #32]\n"
                     "ldp x25, x26, [sp, #48]\n"
                     "ldp x27, x28, [sp, #64]\n"
                     "ldp x29, x30, [sp, #80]\n"
                     "ldp d8, d9, [sp, #96]\n"
                     "ldp d10, d11, [sp, #112]\n"
                     "ldp d12, d13, [sp, #128]\n"
                     "ldp d14, d15, [sp, #144]\n"
                     "add sp, sp, #176\n"
                     "ret\n");
}

// ConvertThreadToFiber(param): the thread's own CPU and stacks become a fiber
SHIM(kernel32_ConvertThreadToFiber, 1) {
    if (current_fiber) {
        LAST_ERROR = 1280;   // ERROR_ALREADY_FIBER
        return 0;
    }
    Fiber *fiber = calloc(1, sizeof *fiber);
    fiber->cpu = c;
    current_fiber = fiber;
    uint32_t guest = fiber_guest_block(fiber, ARG(0));
    wr32(c->fsbase + TEB_FIBER_DATA, guest);
    return guest;
}
SHIM(kernel32_ConvertFiberToThread, 0) {
    Fiber *fiber = current_fiber;
    if (!fiber) {
        LAST_ERROR = 1281;   // ERROR_ALREADY_THREAD
        return 0;
    }
    current_fiber = NULL;
    wr32(c->fsbase + TEB_FIBER_DATA, 0);
    if (!fiber->own_cpu) {   // the converted thread's fiber: nothing else refers to it
        gfree(fiber->guest);
        free(fiber);
    }
    return 1;
}

static void fiber_entry(void) {
    CPU *c = rt_cpu();
    Fiber *fiber = current_fiber;
    uint32_t args[1] = { rd32(fiber->guest) };
    guest_call(c, fiber->start, 1, args);
    rt_log("[fiber] start routine 0x%x returned: ending the thread, as Windows does", fiber->start);
    pthread_exit(NULL);
}

// CreateFiber(stack size, start, param)
SHIM(kernel32_CreateFiber, 3) {
    uint32_t stack_size = ARG(0) < MIN_GUEST_STACK ? MIN_GUEST_STACK : (ARG(0) + 0xFFFFu) & ~0xFFFFu;
    uint32_t stack = gvm_alloc(0, stack_size, 1, 4);
    void *native = mmap(NULL, NATIVE_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (!stack || native == MAP_FAILED) {
        if (stack)
            gvm_free(stack);
        if (native != MAP_FAILED)
            munmap(native, NATIVE_STACK_SIZE);
        LAST_ERROR = 8;   // ERROR_NOT_ENOUGH_MEMORY
        return 0;
    }
    mprotect(native, NATIVE_GUARD, PROT_NONE);   // an overflow faults instead of running into other memory
    Fiber *fiber = calloc(1, sizeof *fiber);
    CPU *cpu = calloc(1, sizeof *cpu);
    cpu->stack_lo = stack;
    cpu->stack_hi = stack + stack_size;
    cpu->esp = cpu->stack_hi - 64;
    cpu->fcw = c->fcw;
    cpu->mxcsr = c->mxcsr;
    fiber->cpu = cpu;
    fiber->own_cpu = 1;
    fiber->start = ARG(1);
    fiber->exception_list = 0xFFFFFFFFu;   // an empty SEH chain
    fiber->host_stack = native;
    fiber->host_size = NATIVE_STACK_SIZE;
    // the first switch "returns" from swap_ctx into fiber_entry
    uintptr_t sp = ((uintptr_t)native + NATIVE_STACK_SIZE - SWAP_FRAME_SIZE) & ~(uintptr_t)0xF;
    memset((void *)sp, 0, SWAP_FRAME_SIZE);
    *(uintptr_t *)(sp + SWAP_FRAME_X30) = (uintptr_t)fiber_entry;
    fiber->host_sp = sp;
    return fiber_guest_block(fiber, ARG(2));
}

// SwitchToFiber(fiber)
SHIM(kernel32_SwitchToFiber, 1) {
    Fiber *to = fiber_of(ARG(0));
    Fiber *from = current_fiber;
    if (!from || !to)
        rt_fatal("SwitchToFiber(0x%x) %s", ARG(0), from ? "to something that isn't a fiber" : "from a thread that isn't one");
    if (to == from)
        return 0;
    RtThread *thread = c->thread;
    uint32_t teb = c->fsbase;
    from->exception_list = rd32(teb + TEB_EXCEPTION_LIST);
    // the target runs on this thread now: its TEB, its runtime thread data
    to->cpu->fsbase = teb;
    to->cpu->thread = thread;
    thread->cpu = to->cpu;
    wr32(teb + TEB_EXCEPTION_LIST, to->exception_list);
    wr32(teb + TEB_STACK_BASE, to->cpu->stack_hi);
    wr32(teb + TEB_STACK_LIMIT, to->cpu->stack_lo);
    wr32(teb + TEB_FIBER_DATA, to->guest);
    current_fiber = to;
    swap_ctx(&from->host_sp, to->host_sp);
    // resumed, perhaps on another thread
    return 0;
}

// DeleteFiber(fiber): a fiber deleting itself ends its thread, as on Windows
SHIM(kernel32_DeleteFiber, 1) {
    Fiber *fiber = fiber_of(ARG(0));
    if (!fiber)
        return 0;
    if (fiber == current_fiber)
        pthread_exit(NULL);
    if (fiber->host_stack)
        munmap(fiber->host_stack, fiber->host_size);
    if (fiber->own_cpu) {
        gvm_free(fiber->cpu->stack_lo);
        free(fiber->cpu);
    }
    gfree(fiber->guest);
    free(fiber);
    return 0;
}
