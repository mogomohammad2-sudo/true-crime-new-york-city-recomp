// Compile-only probe for the portable Xbox guest CPU model on Android ARM64.
// This deliberately does not pretend to be the game or an Android launcher.
#include "cpu/x86_ops.h"

X86_FUNC(tcnyc_android_arm64_probe) {
    X86_LOAD_FLAGS();
    const uint32_t a = ctx.eax;
    const uint32_t b = ctx.ebx;
    ctx.eax = a + b;
    ctx.edx = X86_PARITY(a ^ b);
    X86_SAVE_FLAGS();
    X86_BARRIER();
}

extern "C" uint64_t tcnyc_android_arm64_helper_probe(X86Context& ctx) {
    x87_push(ctx, 1.25);
    const double value = x87_round(ctx, ctx.st[ctx.top]);
    x87_pop(ctx);
    return static_cast<uint64_t>(value);
}
