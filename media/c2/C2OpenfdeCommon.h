/* SPDX-License-Identifier: Apache-2.0 */
#ifndef C2_OPENFDE_COMMON_H
#define C2_OPENFDE_COMMON_H

#include <stdint.h>

namespace android {

struct C2OpenfdeComponentInfo {
    const char* name;
    const char* mediaType;
    uint32_t codec;  // FdeCodecId
};

}  // namespace android

#endif  // C2_OPENFDE_COMMON_H
