// SPDX-License-Identifier: GPL-3.0-only

#ifndef UNITY_COMPILER_PROTOCOL_H
#define UNITY_COMPILER_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

/* initializeCompiler emits a signed mask followed by 25 (2021) or 26
 * (2022) feature/version pairs. Reserved high mask bits remain set. */
#define UNITY_COMPILER_PLATFORM_COUNT 25U
#define UNITY_COMPILER_PLATFORM_MASK UINT32_C(0x01ffffff)
#define UNITY_COMPILER_MAX_PLATFORM_COUNT 26U

typedef enum {
    UNITY_COMPILER_PROTOCOL_2021_3 = 0,
    UNITY_COMPILER_PROTOCOL_2022_3,
} UnityCompilerProtocol;

/* Zero for an unsupported protocol. The existing count/mask constants retain
 * their 2021 meaning; a platform mask never selects a protocol implicitly. */
size_t unity_compiler_protocol_platform_count(UnityCompilerProtocol protocol);

#endif
