/*
 * qssr_vulkan_bridge.h - developer-facing Vulkan/RADV to Agc bridge for
 * base-PS5 QSSR (/app0/psml/libScePsmlMfsr2b.prx, sce::Psml::Mfsr2b).
 *
 * Synchronous v1 scope:
 *   - bridge-owned, GPU-granted anonymous blocks imported into RADV as
 *     host-pointer VkImages (VK_EXT_external_memory_host);
 *   - linear or OPTIMAL RGBA8 images mapped to raw Agc descriptor fmt 0x38
 *     (linear kind 0x90000fac, OPTIMAL tiled kind 0x91b00fac);
 *   - linked Agc submit/barrier/completion-marker synchronization.
 *
 * This is not yet a RADV frame-graph exporter for app-owned VkImages.
 * Applications use qssrBridgeCreateImage() images for QSSR roles, transition
 * them to VK_IMAGE_LAYOUT_GENERAL on their Vulkan queue, then call
 * qssrBridgeDispatch(). qssrBridgeDispatch() waits for that queue with
 * vkQueueWaitIdle before linked Agc submission; after return, output is
 * ready in GENERAL layout for the next Vulkan submission.
 *
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef QSSR_VULKAN_BRIDGE_H
#define QSSR_VULKAN_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QssrBridge QssrBridge;

typedef enum QssrBridgeRole {
    QSSR_BRIDGE_ROLE_OUTPUT = 0,
    QSSR_BRIDGE_ROLE_COLOR = 1,
    QSSR_BRIDGE_ROLE_MOTION = 2,
    QSSR_BRIDGE_ROLE_DEPTH = 3,
    QSSR_BRIDGE_ROLE_EXPOSURE = 4,
    QSSR_BRIDGE_ROLE_MASK = 5        /* reserved: rejected until mask fmt exists */
} QssrBridgeRole;

typedef enum QssrBridgeTiling {
    QSSR_BRIDGE_TILING_LINEAR = 0,
    QSSR_BRIDGE_TILING_OPTIMAL = 1
} QssrBridgeTiling;

enum {
    QSSR_BRIDGE_DESC_FMT_RGBA8 = 0x38
};

typedef struct QssrBridgeParams {
    uint32_t width;
    uint32_t height;
    uint32_t colorSpace;          /* 0 for the validated path */
    const char *modulePath;       /* NULL => /app0/psml/libScePsmlMfsr2b.prx */
    uint32_t reserved0;
    uint32_t reserved1;
} QssrBridgeParams;

typedef struct QssrBridgeImageDesc {
    QssrBridgeRole role;
    uint32_t width;
    uint32_t height;
    QssrBridgeTiling tiling;
    uint32_t rawFormat;           /* 0 => QSSR_BRIDGE_DESC_FMT_RGBA8 (0x38) */
    uint32_t reserved0;
} QssrBridgeImageDesc;

typedef struct QssrBridgeImage {
    VkImage image;
    VkDeviceMemory memory;
    uint32_t width;
    uint32_t height;
    uint32_t role;
    uint32_t tiling;
    uint32_t rawFormat;
    uint32_t reserved0;
    uint32_t descriptor[16];
    void *block;
    size_t blockSize;
} QssrBridgeImage;

typedef struct QssrBridgeRect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} QssrBridgeRect;

typedef struct QssrBridgeFrame {
    const QssrBridgeImage *output;
    const QssrBridgeImage *color;
    const QssrBridgeImage *motion;
    const QssrBridgeImage *depth;
    const QssrBridgeImage *exposure;        /* optional linear-mode exposure */
    const QssrBridgeImage *mask;            /* reserved: must be NULL for now */
    float preExposure;
    QssrBridgeRect renderRect;
    float jitterX, jitterY;
    float motionVectorScaleX, motionVectorScaleY;
    float motionVectorOffsetX, motionVectorOffsetY;
    float nearZ, farZ;
    uint32_t perceptualEncoding;            /* byte dp+0x66 */
    uint32_t optionFlags;                   /* dp+0x68 */
    uint32_t smallParticleMaskBitMask;      /* byte dp+0x67 */
    float sharpness;                        /* dp+0x6c */
} QssrBridgeFrame;

/* Bridge-internal failures: positive 0x7fff0000-range values, never Psml's
 * signed 0x8a8a.... returns. rc == 0 is success everywhere. Output arguments
 * (`bridgeOut`, `imageOut`, `emittedWords`, `readbackWord`) are zeroed on
 * entry whenever their pointer is non-NULL, including on failure. */
enum {
    QSSR_BRIDGE_ERR_INVALID_ARGUMENT = 0x7fff0001,
    QSSR_BRIDGE_ERR_MODULE_LOAD = 0x7fff0002,
    QSSR_BRIDGE_ERR_MODULE_RESOLVE = 0x7fff0003,
    QSSR_BRIDGE_ERR_MODULE_INIT = 0x7fff0004,
    QSSR_BRIDGE_ERR_CONTEXT_REQUIREMENT = 0x7fff0005,
    QSSR_BRIDGE_ERR_DIRECT_MEMORY = 0x7fff0006,
    QSSR_BRIDGE_ERR_CONTEXT_CREATE = 0x7fff0007,
    QSSR_BRIDGE_ERR_VULKAN = 0x7fff0008,
    QSSR_BRIDGE_ERR_UNSUPPORTED_FORMAT = 0x7fff0009,
    QSSR_BRIDGE_ERR_DISPATCH_FAILED = 0x7fff000a,
    QSSR_BRIDGE_ERR_SUBMIT_FAILED = 0x7fff000b,
    QSSR_BRIDGE_ERR_MARKER_TIMEOUT = 0x7fff000c,
    QSSR_BRIDGE_ERR_OUT_OF_MEMORY = 0x7fff000d
};

/* Fill frame with validated-path defaults for this bridge resolution. */
void qssrBridgeFrameDefaults(QssrBridgeFrame *frame, uint32_t outputWidth,
                             uint32_t outputHeight);

/* Create/destroy bridge runtime (module, context, direct memory, Agc ring). */
int32_t qssrBridgeCreate(VkPhysicalDevice physicalDevice, VkDevice device,
                         VkQueue queue, uint32_t queueFamily,
                         const QssrBridgeParams *params,
                         QssrBridge **bridgeOut);
void qssrBridgeDestroy(QssrBridge *bridge);

/* Create/destroy bridge-owned GPU-granted host-pointer VkImages. Accepted
 * roles are output/color/motion/depth/exposure. MASK is reserved and returns
 * QSSR_BRIDGE_ERR_UNSUPPORTED_FORMAT because this bridge only emits raw RGBA8
 * descriptors; unknown role values return INVALID_ARGUMENT. rawFormat 0 means
 * RGBA8 (0x38); any other value returns UNSUPPORTED_FORMAT. Invalid arguments
 * zero imageOut without creating Vulkan resources. */
int32_t qssrBridgeCreateImage(QssrBridge *bridge,
                              const QssrBridgeImageDesc *desc,
                              QssrBridgeImage *imageOut);
void qssrBridgeDestroyImage(QssrBridge *bridge, QssrBridgeImage *image);

/* Synchronously dispatch one QSSR frame. Inputs must already be populated
 * and in VK_IMAGE_LAYOUT_GENERAL on bridge's queue. Required output/color/
 * motion/depth images must be non-NULL with non-NULL handles. Optional
 * exposure may be NULL or a bridge image with a non-NULL handle (linear mode
 * forwards it at dp+0x20); frame.mask must be NULL (returns
 * UNSUPPORTED_FORMAT when supplied) until mask raw formats are implemented.
 * Invalid/null handles return INVALID_ARGUMENT. Returns Psml rc (0 on
 * success) or QSSR_BRIDGE_ERR_*. emittedWords receives Psml-emitted command
 * words on successful dispatch (and zero otherwise). */
int32_t qssrBridgeDispatch(QssrBridge *bridge, const QssrBridgeFrame *frame,
                           uint32_t *emittedWords);

/* Convenience wrapper owning module and images for the validated single-color
 * smoke path (linear RGBA8 UNORM, flags/perceptual linear defaults). Validates
 * arguments like qssrBridgeCreate/dispatch, zeroes readbackWord on entry when
 * non-NULL, accepts readbackWord == NULL, and verifies every pixel equals
 * colorWord (returning DISPATCH_FAILED on mismatch). */
int32_t qssrBridgeRunSolidSmoke(VkPhysicalDevice physicalDevice,
                                VkDevice device, VkQueue queue,
                                uint32_t queueFamily, uint32_t width,
                                uint32_t height, QssrBridgeTiling tiling,
                                uint32_t colorWord, uint32_t *readbackWord);

#ifdef __cplusplus
}
#endif

#endif /* QSSR_VULKAN_BRIDGE_H */
