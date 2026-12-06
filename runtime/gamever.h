/* gamever.h - guest addresses that differ between game builds. GAMEVER is set by tools/build_game.sh from the main
 * module's build id (work/exefs/modules.json): 0 = 1.0.0 (v0), 13 = 13.0.5. Addresses found with tools/anchors.py
 * (masked signatures / exported symbol names) and checked by hand (v13port_backup_20261203/README.md). */
#pragma once
#ifndef GAMEVER
#define GAMEVER 0
#endif
#if GAMEVER == 0
#define GV_BASE_SUBSDK0    0x0E600000ULL   /* module load addresses: tools/layout.py */
#define GV_BASE_SDK        0x0EE00000ULL
#define GV_TLS_BASE        0x0FC00000ULL   /* just below the stack region */
#define GV_STACK_BASE      0x10000000ULL
#define GV_STACK_SIZE      0x10000000ULL
#define GV_FIBER_INIT_A    0x0EEB3130ULL   /* nn::os::detail::FiberImplByHorizon::Initialize */
#define GV_FIBER_DISPATCH_A 0x0EEB318CULL  /* nn::os::detail::DispatchFiberContext */
#define GV_FIBER_INIT_B    0x0F2D1450ULL   /* PLT stubs of the same two functions */
#define GV_FIBER_DISPATCH_B 0x0F2D1470ULL
#define GV_ABORT           0x0F287C34ULL   /* sdk!abort */
#define GV_UNWIND_JUMPTO   0x0F27C6A8ULL   /* libunwind Registers_arm64::jumpto */
#define GV_TERMINATE       0x0F27531CULL   /* std::__terminate */
#define GV_NVN_BOOTSTRAP   0x0F1E95B0ULL   /* sdk!nvnBootstrapLoader */
#elif GAMEVER == 13
/* main is bigger: subsdk0 and sdk sit 0x1000000 higher (tools/layout.py), so the sdk (0x0FE00000-0x10AFB000) would
 * overlap the v0 TLS block and stack region: both move up, the stack region ends where the heap starts */
#define GV_BASE_SUBSDK0    0x0F600000ULL
#define GV_BASE_SDK        0x0FE00000ULL
#define GV_TLS_BASE        0x11000000ULL
#define GV_STACK_BASE      0x11400000ULL
#define GV_STACK_SIZE      0x0EC00000ULL
#define GV_FIBER_INIT_A    0x10137E40ULL
#define GV_FIBER_DISPATCH_A 0x10137E9CULL
#define GV_FIBER_INIT_B    0x10336A60ULL
#define GV_FIBER_DISPATCH_B 0x10336A90ULL
#define GV_ABORT           0x102CBD78ULL
#define GV_UNWIND_JUMPTO   0x10321F24ULL
#define GV_TERMINATE       0x102C7370ULL
#define GV_NVN_BOOTSTRAP   0x10254D90ULL
#else
#error "unknown GAMEVER"
#endif
