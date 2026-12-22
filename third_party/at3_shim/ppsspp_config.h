/* Shim for the PPSSPP-internal config header used by at3_standalone. */
#pragma once
#define PPSSPP_ARCH(x) (PPSSPP_ARCH_##x)
#if defined(__x86_64__) || defined(_M_X64)
#define PPSSPP_ARCH_AMD64 1
#define PPSSPP_ARCH_X86 0
#define PPSSPP_ARCH_SSE2 1
#define PPSSPP_ARCH_ARM_NEON 0
#define PPSSPP_ARCH_ARM64 0
#elif defined(__ARM_NEON) || defined(__ARM_NEON__)
#define PPSSPP_ARCH_AMD64 0
#define PPSSPP_ARCH_X86 0
#define PPSSPP_ARCH_SSE2 0
#define PPSSPP_ARCH_ARM_NEON 1
#define PPSSPP_ARCH_ARM64 0
#else
#define PPSSPP_ARCH_AMD64 0
#define PPSSPP_ARCH_X86 0
#define PPSSPP_ARCH_SSE2 0
#define PPSSPP_ARCH_ARM_NEON 0
#define PPSSPP_ARCH_ARM64 0
#endif
