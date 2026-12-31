/*
 * qssr_vulkan_bridge.cpp - synchronous Vulkan/RADV to Agc bridge for
 * base-PS5 QSSR (sce::Psml::Mfsr2b).
 *
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "qssr_vulkan_bridge.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

extern "C" int sceKernelLoadStartModule(const char *path, size_t args,
                                        const void *argp,
                                        uint32_t flags, const void *option,
                                        int *result);
extern "C" int sceKernelStopUnloadModule(int handle, size_t args,
                                         const void *argp,
                                         uint32_t flags,
                                         const void *option, int *result);
extern "C" int64_t sceKernelGetDirectMemorySize(void);
extern "C" int32_t sceKernelAllocateDirectMemory(int64_t searchStart,
                                                 int64_t searchEnd,
                                                 size_t length,
                                                 size_t alignment, int type,
                                                 int64_t *physicalStart);
extern "C" int32_t sceKernelMapDirectMemory(void **address, size_t length,
                                            int protection, int flags,
                                            int64_t directStart,
                                            size_t alignment);
extern "C" int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
extern "C" int32_t sceKernelMprotect(const void *address, size_t length,
                                     int protection);
extern "C" int32_t sceKernelUsleep(uint32_t microseconds);
extern "C" int32_t sceAgcDriverSubmitDcb(void *description);
extern "C" int32_t sceAgcSuspendPoint(void);

namespace {

constexpr uint32_t kLinearDescriptorKind = 0x90000000u | 0x0facu;
constexpr uint32_t kTiledDescriptorKind = 0x91b00000u | 0x0facu;
constexpr size_t kCmdBlockSize = 0x40000;
constexpr uint32_t kCmdBlockWords = kCmdBlockSize / sizeof(uint32_t);
constexpr uint32_t kMarkerWordIndex = 0xf000;

struct PsmlModuleInfoSegment {
    void *address;
    uint32_t size;
    int32_t protection;
};

struct PsmlModuleInfo {
    size_t size;
    char name[256];
    PsmlModuleInfoSegment segments[4];
    uint32_t segmentCount;
    uint8_t fingerprint[20];
};

extern "C" int32_t sceKernelGetModuleInfo(int32_t handle,
                                          PsmlModuleInfo *info);

struct AgcCommandBuffer {
    uint32_t *bottom;
    uint32_t *top;
    uint32_t *up;
    uint32_t *down;
    uintptr_t callback;
    void *user_data;
    uint32_t reserved_dwords;
    uint32_t padding;
};

struct AgcSubmitDescription {
    void *words;
    uint32_t word_count;
    uint8_t flag;
    uint8_t padding[3];
};

inline void put32(void *base, size_t off, uint32_t value) {
    memcpy(static_cast<uint8_t *>(base) + off, &value, sizeof(value));
}
inline void put64(void *base, size_t off, uint64_t value) {
    memcpy(static_cast<uint8_t *>(base) + off, &value, sizeof(value));
}
inline void putFloat(void *base, size_t off, float value) {
    memcpy(static_cast<uint8_t *>(base) + off, &value, sizeof(value));
}

void flushCache(const void *address, size_t bytes) {
    const uintptr_t first =
        reinterpret_cast<uintptr_t>(address) & ~uintptr_t{63};
    const uintptr_t end = reinterpret_cast<uintptr_t>(address) + bytes;
    for (uintptr_t at = first; at < end; at += 64) {
        asm volatile("clflush (%0)" ::"r"(at) : "memory");
    }
    asm volatile("mfence" ::: "memory");
}

size_t roundUp(size_t value, size_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

void destroyImageContents(QssrBridgeImage &image) {
    if (image.image != VK_NULL_HANDLE && image.memory != VK_NULL_HANDLE) {
        /* Caller destroys with bridge device in qssrBridgeDestroyImage. */
    }
}

void buildDescriptor(QssrBridgeImage &image, uint64_t address) {
    memset(image.descriptor, 0, sizeof(image.descriptor));
    const uint32_t wm1 = image.width > 0 ? image.width - 1u : 0u;
    const uint32_t hm1 = image.height > 0 ? image.height - 1u : 0u;
    put32(image.descriptor, 0x00, static_cast<uint32_t>(address >> 8));
    put32(image.descriptor, 0x04,
          (image.rawFormat << 20) | ((wm1 & 3u) << 30) |
              static_cast<uint32_t>(address >> 40));
    put32(image.descriptor, 0x08,
          (wm1 >> 2) | ((hm1 & 0x3fffu) << 14) | 0x80000000u);
    put32(image.descriptor, 0x0c,
          (image.tiling == QSSR_BRIDGE_TILING_OPTIMAL ? kTiledDescriptorKind
                                                      : kLinearDescriptorKind));
    put32(image.descriptor, 0x10, 0);
    put32(image.descriptor, 0x14, 0x00400000u);
}

bool findMemoryType(VkPhysicalDevice physical, uint32_t bits,
                    VkMemoryPropertyFlags required, uint32_t *indexOut) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    bool found = false;
    uint32_t foundIndex = 0;
    for (uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((bits & (1u << index)) == 0 ||
            (properties.memoryTypes[index].propertyFlags & required) != required) {
            continue;
        }
        if (!found ||
            (((properties.memoryTypes[index].propertyFlags &
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) &&
             ((properties.memoryTypes[foundIndex].propertyFlags &
               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0))) {
            foundIndex = index;
            found = true;
        }
    }
    if (found) {
        *indexOut = foundIndex;
    }
    return found;
}

void imageBarrier(VkCommandBuffer command, VkImage image,
                  VkImageLayout oldLayout, VkImageLayout newLayout,
                  VkPipelineStageFlags srcStage,
                  VkPipelineStageFlags dstStage, VkAccessFlags srcAccess,
                  VkAccessFlags dstAccess) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(command, srcStage, dstStage, 0, 0, nullptr, 0,
                         nullptr, 1, &barrier);
}

struct PsmlExports {
    int32_t (*init)(void);
    int32_t (*getSharedResourcesInitRequirement)(void *, const void *,
                                                const void *);
    int32_t (*createSharedResources)(void *, const void *, const void *);
    int32_t (*releaseSharedResources)(void *);
    int32_t (*getContextInitRequirement)(void *, const void *, const void *,
                                        const void *);
    int32_t (*createContext)(void *, const void *, const void *, const void *);
    int32_t (*releaseContext)(void *);
    int32_t (*dispatch)(const void *, void *, const void *);
};

bool loadPsml(const char *path, PsmlExports *exports, int *handleOut,
              uintptr_t *baseOut) {
    int status = 0;
    const int handle = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr,
                                                &status);
    if (handle < 0) {
        return false;
    }
    PsmlModuleInfo info{};
    info.size = sizeof(info);
    if (sceKernelGetModuleInfo(handle, &info) != 0 ||
        info.segmentCount == 0 || info.segments[0].address == nullptr) {
        sceKernelStopUnloadModule(handle, 0, nullptr, 0, nullptr, nullptr);
        return false;
    }
    const uintptr_t base =
        reinterpret_cast<uintptr_t>(info.segments[0].address);
    memset(exports, 0, sizeof(*exports));
    exports->init = reinterpret_cast<decltype(exports->init)>(base + 0xd0);
    exports->getSharedResourcesInitRequirement =
        reinterpret_cast<decltype(exports->getSharedResourcesInitRequirement)>(
            base + 0xe0);
    exports->createSharedResources =
        reinterpret_cast<decltype(exports->createSharedResources)>(base + 0xf0);
    exports->releaseSharedResources =
        reinterpret_cast<decltype(exports->releaseSharedResources)>(base +
                                                                    0x100);
    exports->getContextInitRequirement =
        reinterpret_cast<decltype(exports->getContextInitRequirement)>(
            base + 0x110);
    exports->createContext =
        reinterpret_cast<decltype(exports->createContext)>(base + 0x120);
    exports->releaseContext =
        reinterpret_cast<decltype(exports->releaseContext)>(base + 0x130);
    exports->dispatch =
        reinterpret_cast<decltype(exports->dispatch)>(base + 0x140);
    *handleOut = handle;
    *baseOut = base;
    return true;
}

bool submitAndWaitMarker(AgcCommandBuffer &cmd, uint32_t *marker,
                         uint32_t markerSequence, uint32_t *wordCountOut) {
    const uint32_t markerValue = 0x51515300u | (markerSequence & 0xffu);
    *marker = 0;
    uint32_t *at = cmd.up;
    const uint32_t barrier[8] = {
        0xc0064900u, 0x0000c52du, 0x00010000u, 0u,
        0u,          0u,          0u,          0u,
    };
    memcpy(at, barrier, sizeof(barrier));
    at += 8;
    const uint64_t markerAddress =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(marker));
    const uint32_t completion[8] = {
        0xc0064900u,
        ((0x30cu << 12) | (5u << 8) | 20u),
        0x20000000u,
        static_cast<uint32_t>(markerAddress),
        static_cast<uint32_t>(markerAddress >> 32),
        markerValue,
        0u,
        0u,
    };
    memcpy(at, completion, sizeof(completion));
    at += 8;
    cmd.up = at;
    const uint32_t wordCount =
        static_cast<uint32_t>(cmd.up - cmd.bottom);
    flushCache(cmd.bottom, static_cast<size_t>(wordCount) * sizeof(uint32_t));
    flushCache(marker, sizeof(uint32_t));
    AgcSubmitDescription desc{cmd.bottom, wordCount, 0, {0, 0, 0}};
    if (wordCountOut != nullptr) {
        *wordCountOut = wordCount;
    }
    if (sceAgcDriverSubmitDcb(&desc) != 0) {
        return false;
    }
    if (sceAgcSuspendPoint() != 0) {
        return false;
    }
    for (uint32_t polls = 0; polls < 4000; ++polls) {
        flushCache(marker, sizeof(uint32_t));
        if (*marker == markerValue) {
            return true;
        }
        sceKernelUsleep(1000);
    }
    return false;
}

} // namespace

struct QssrBridge {
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    uint32_t queueFamily;
    uint32_t width;
    uint32_t height;
    uint32_t colorSpace;
    int moduleHandle;
    uintptr_t moduleBase;
    PsmlExports psml;
    uint64_t contextBlockStart;
    uint64_t contextBlockSize;
    uint64_t contextBlockAlignment;
    void *context;
    uint32_t *cmdWords;
    void *cmdBlock;
    int64_t cmdPhysical;
    size_t cmdMapSize;
    uint32_t markerSequence;
};

void qssrBridgeFrameDefaults(QssrBridgeFrame *frame, uint32_t outputWidth,
                             uint32_t outputHeight) {
    if (frame == nullptr) {
        return;
    }
    memset(frame, 0, sizeof(*frame));
    frame->preExposure = 1.0f;
    frame->renderRect.x = 0;
    frame->renderRect.y = 0;
    frame->renderRect.width = outputWidth;
    frame->renderRect.height = outputHeight;
    frame->jitterX = 0.0f;
    frame->jitterY = 0.0f;
    frame->motionVectorScaleX = 1.0f;
    frame->motionVectorScaleY = 1.0f;
    frame->motionVectorOffsetX = 0.0f;
    frame->motionVectorOffsetY = 0.0f;
    frame->nearZ = 0.1f;
    frame->farZ = 1000.0f;
    frame->perceptualEncoding = 0;
    frame->optionFlags = 0;
    frame->smallParticleMaskBitMask = 0;
    frame->sharpness = 0.5f;
}

int32_t qssrBridgeCreate(VkPhysicalDevice physicalDevice, VkDevice device,
                         VkQueue queue, uint32_t queueFamily,
                         const QssrBridgeParams *params,
                         QssrBridge **bridgeOut) {
    if (bridgeOut != nullptr) {
        *bridgeOut = nullptr;
    }
    if (physicalDevice == VK_NULL_HANDLE || device == VK_NULL_HANDLE ||
        queue == VK_NULL_HANDLE || params == nullptr ||
        bridgeOut == nullptr || params->width == 0 || params->height == 0 ||
        params->width > 3840 || params->height > 2160 ||
        params->colorSpace != 0) {
        return QSSR_BRIDGE_ERR_INVALID_ARGUMENT;
    }
    QssrBridge *bridge = static_cast<QssrBridge *>(calloc(1, sizeof(QssrBridge)));
    if (bridge == nullptr) {
        return QSSR_BRIDGE_ERR_OUT_OF_MEMORY;
    }
    bridge->physical = physicalDevice;
    bridge->device = device;
    bridge->queue = queue;
    bridge->queueFamily = queueFamily;
    bridge->width = params->width;
    bridge->height = params->height;
    bridge->colorSpace = params->colorSpace;
    bridge->moduleHandle = -1;
    bridge->cmdPhysical = -1;

    const char *modulePath =
        params->modulePath != nullptr ? params->modulePath
                                      : "/app0/psml/libScePsmlMfsr2b.prx";
    if (!loadPsml(modulePath, &bridge->psml, &bridge->moduleHandle,
                  &bridge->moduleBase)) {
        qssrBridgeDestroy(bridge);
        return QSSR_BRIDGE_ERR_MODULE_LOAD;
    }
    if (bridge->psml.init == nullptr || bridge->psml.createContext == nullptr ||
        bridge->psml.getContextInitRequirement == nullptr ||
        bridge->psml.releaseContext == nullptr ||
        bridge->psml.dispatch == nullptr) {
        qssrBridgeDestroy(bridge);
        return QSSR_BRIDGE_ERR_MODULE_RESOLVE;
    }
    const int32_t initRc = bridge->psml.init();
    if (initRc != 0) {
        qssrBridgeDestroy(bridge);
        return QSSR_BRIDGE_ERR_MODULE_INIT;
    }

    uint8_t ctxParams[0x40]{};
    put32(ctxParams, 0x00, 0);
    put32(ctxParams, 0x04, 0);
    put32(ctxParams, 0x28, 0);
    memcpy(ctxParams + 0x28, &bridge->width, sizeof(uint16_t));
    memcpy(ctxParams + 0x2a, &bridge->height, sizeof(uint16_t));
    put32(ctxParams, 0x2c, bridge->colorSpace);

    uint64_t req[3]{};
    const int32_t reqRc =
        bridge->psml.getContextInitRequirement(req, ctxParams, nullptr, nullptr);
    if (reqRc != 0 || req[0] == 0 || req[1] == 0) {
        qssrBridgeDestroy(bridge);
        return QSSR_BRIDGE_ERR_CONTEXT_REQUIREMENT;
    }
    bridge->contextBlockSize = req[0];
    bridge->contextBlockAlignment = req[1];
    const int64_t totalDirect = sceKernelGetDirectMemorySize();
    int64_t contextPhys = -1;
    const int32_t allocRc = sceKernelAllocateDirectMemory(
        0, totalDirect, static_cast<size_t>(bridge->contextBlockSize),
        static_cast<size_t>(bridge->contextBlockAlignment), 12, &contextPhys);
    if (allocRc != 0 || contextPhys < 0) {
        qssrBridgeDestroy(bridge);
        return QSSR_BRIDGE_ERR_DIRECT_MEMORY;
    }
    bridge->contextBlockStart = static_cast<uint64_t>(contextPhys);

    alignas(64) uint64_t blockRecord[2] = {
        bridge->contextBlockStart, bridge->contextBlockSize,
    };
    uint8_t ctxReal[0x40]{};
    memcpy(ctxReal, ctxParams, sizeof(ctxReal));
    put64(ctxReal, 0x10,
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(blockRecord)));
    put64(ctxReal, 0x18, 1);
    void *context = nullptr;
    const int32_t createRc =
        bridge->psml.createContext(&context, ctxReal, nullptr, nullptr);
    if (createRc != 0 || context == nullptr) {
        qssrBridgeDestroy(bridge);
        return QSSR_BRIDGE_ERR_CONTEXT_CREATE;
    }
    bridge->context = context;

    const int64_t allocCmdRc = sceKernelAllocateDirectMemory(
        0, sceKernelGetDirectMemorySize(), kCmdBlockSize, 0x10000, 0,
        &bridge->cmdPhysical);
    int32_t mapCmdRc = allocCmdRc;
    if (allocCmdRc == 0) {
        mapCmdRc = sceKernelMapDirectMemory(&bridge->cmdBlock, kCmdBlockSize,
                                            0x33, 0, bridge->cmdPhysical,
                                            0x10000);
    }
    if (allocCmdRc != 0 || mapCmdRc != 0 || bridge->cmdBlock == nullptr) {
        qssrBridgeDestroy(bridge);
        return QSSR_BRIDGE_ERR_SUBMIT_FAILED;
    }
    bridge->cmdMapSize = kCmdBlockSize;
    bridge->cmdWords = static_cast<uint32_t *>(bridge->cmdBlock);
    memset(bridge->cmdWords, 0, bridge->cmdMapSize);
    bridge->markerSequence = 1;
    *bridgeOut = bridge;
    return 0;
}

void qssrBridgeDestroy(QssrBridge *bridge) {
    if (bridge == nullptr) {
        return;
    }
    if (bridge->context != nullptr && bridge->psml.releaseContext != nullptr) {
        bridge->psml.releaseContext(bridge->context);
    }
    if (bridge->contextBlockStart != 0 && bridge->contextBlockSize != 0) {
        sceKernelReleaseDirectMemory(
            static_cast<int64_t>(bridge->contextBlockStart),
            static_cast<size_t>(bridge->contextBlockSize));
    }
    if (bridge->cmdPhysical >= 0) {
        sceKernelReleaseDirectMemory(bridge->cmdPhysical, kCmdBlockSize);
    }
    if (bridge->moduleHandle >= 0) {
        sceKernelStopUnloadModule(bridge->moduleHandle, 0, nullptr, 0, nullptr,
                                  nullptr);
    }
    free(bridge);
}

int32_t qssrBridgeCreateImage(QssrBridge *bridge,
                              const QssrBridgeImageDesc *desc,
                              QssrBridgeImage *imageOut) {
    if (imageOut != nullptr) {
        memset(imageOut, 0, sizeof(*imageOut));
    }
    if (bridge == nullptr || desc == nullptr || imageOut == nullptr ||
        desc->width == 0 || desc->height == 0 ||
        (desc->tiling != QSSR_BRIDGE_TILING_LINEAR &&
         desc->tiling != QSSR_BRIDGE_TILING_OPTIMAL)) {
        return QSSR_BRIDGE_ERR_INVALID_ARGUMENT;
    }
    switch (desc->role) {
    case QSSR_BRIDGE_ROLE_OUTPUT:
    case QSSR_BRIDGE_ROLE_COLOR:
    case QSSR_BRIDGE_ROLE_MOTION:
    case QSSR_BRIDGE_ROLE_DEPTH:
    case QSSR_BRIDGE_ROLE_EXPOSURE:
    case QSSR_BRIDGE_ROLE_MASK:
        break;
    default:
        return QSSR_BRIDGE_ERR_INVALID_ARGUMENT;
    }
    const uint32_t rawFormat =
        desc->rawFormat != 0 ? desc->rawFormat : QSSR_BRIDGE_DESC_FMT_RGBA8;
    if (rawFormat != QSSR_BRIDGE_DESC_FMT_RGBA8 ||
        desc->role == QSSR_BRIDGE_ROLE_MASK) {
        return QSSR_BRIDGE_ERR_UNSUPPORTED_FORMAT;
    }
    const bool optimal = desc->tiling == QSSR_BRIDGE_TILING_OPTIMAL;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.pNext = &external;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {desc->width, desc->height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = optimal ? VK_IMAGE_TILING_OPTIMAL
                               : VK_IMAGE_TILING_LINEAR;
    imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                      VK_IMAGE_USAGE_SAMPLED_BIT |
                      (optimal ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0u);
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(bridge->device, &imageInfo, nullptr, &image) !=
        VK_SUCCESS) {
        return QSSR_BRIDGE_ERR_VULKAN;
    }
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(bridge->device, image, &requirements);

    const size_t mappedSize =
        roundUp(static_cast<size_t>(requirements.size), 0x4000u);
    const size_t spanSize = mappedSize + 0x10000u;
    void *rawMapping = mmap(nullptr, spanSize, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rawMapping == MAP_FAILED || rawMapping == nullptr) {
        vkDestroyImage(bridge->device, image, nullptr);
        return QSSR_BRIDGE_ERR_OUT_OF_MEMORY;
    }
    const uintptr_t rawAddr = reinterpret_cast<uintptr_t>(rawMapping);
    const uintptr_t alignedAddr = (rawAddr + 0xffffu) & ~uintptr_t{0xffffu};
    const size_t prefix = static_cast<size_t>(alignedAddr - rawAddr);
    const size_t suffix = spanSize - prefix - mappedSize;
    if (prefix != 0) {
        munmap(rawMapping, prefix);
    }
    void *block = reinterpret_cast<void *>(alignedAddr);
    if (suffix != 0) {
        munmap(static_cast<uint8_t *>(block) + mappedSize, suffix);
    }
    if (sceKernelMprotect(block, mappedSize, 0x33) != 0) {
        munmap(block, mappedSize);
        vkDestroyImage(bridge->device, image, nullptr);
        return QSSR_BRIDGE_ERR_OUT_OF_MEMORY;
    }
    VkMemoryHostPointerPropertiesEXT pointerProperties{};
    pointerProperties.sType =
        VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
    if (vkGetMemoryHostPointerPropertiesEXT == nullptr ||
        vkGetMemoryHostPointerPropertiesEXT(
            bridge->device,
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, block,
            &pointerProperties) != VK_SUCCESS ||
        pointerProperties.memoryTypeBits == 0) {
        munmap(block, mappedSize);
        vkDestroyImage(bridge->device, image, nullptr);
        return QSSR_BRIDGE_ERR_VULKAN;
    }
    uint32_t memoryType = 0;
    if (!findMemoryType(bridge->physical, pointerProperties.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        &memoryType)) {
        munmap(block, mappedSize);
        vkDestroyImage(bridge->device, image, nullptr);
        return QSSR_BRIDGE_ERR_VULKAN;
    }
    VkImportMemoryHostPointerInfoEXT import{};
    import.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
    import.handleType =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    import.pHostPointer = block;
    VkMemoryAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.pNext = &import;
    allocate.allocationSize =
        roundUp(static_cast<size_t>(requirements.size), 0x4000u);
    allocate.memoryTypeIndex = memoryType;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(bridge->device, &allocate, nullptr, &memory) !=
        VK_SUCCESS) {
        munmap(block, mappedSize);
        vkDestroyImage(bridge->device, image, nullptr);
        return QSSR_BRIDGE_ERR_VULKAN;
    }
    if (vkBindImageMemory(bridge->device, image, memory, 0) != VK_SUCCESS) {
        vkFreeMemory(bridge->device, memory, nullptr);
        munmap(block, mappedSize);
        vkDestroyImage(bridge->device, image, nullptr);
        return QSSR_BRIDGE_ERR_VULKAN;
    }
    imageOut->image = image;
    imageOut->memory = memory;
    imageOut->width = desc->width;
    imageOut->height = desc->height;
    imageOut->role = static_cast<uint32_t>(desc->role);
    imageOut->tiling = static_cast<uint32_t>(desc->tiling);
    imageOut->rawFormat = rawFormat;
    imageOut->block = block;
    imageOut->blockSize = mappedSize;
    buildDescriptor(*imageOut,
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(block)));
    return 0;
}

void qssrBridgeDestroyImage(QssrBridge *bridge, QssrBridgeImage *image) {
    if (bridge == nullptr || image == nullptr) {
        return;
    }
    if (image->image != VK_NULL_HANDLE) {
        vkDestroyImage(bridge->device, image->image, nullptr);
    }
    if (image->memory != VK_NULL_HANDLE) {
        vkFreeMemory(bridge->device, image->memory, nullptr);
    }
    if (image->block != nullptr && image->blockSize != 0) {
        munmap(image->block, image->blockSize);
    }
    memset(image, 0, sizeof(*image));
}

int32_t qssrBridgeDispatch(QssrBridge *bridge, const QssrBridgeFrame *frame,
                           uint32_t *emittedWords) {
    if (emittedWords != nullptr) {
        *emittedWords = 0;
    }
    if (bridge == nullptr || frame == nullptr || frame->output == nullptr ||
        frame->color == nullptr || frame->motion == nullptr ||
        frame->depth == nullptr || frame->output->image == VK_NULL_HANDLE ||
        frame->color->image == VK_NULL_HANDLE ||
        frame->motion->image == VK_NULL_HANDLE ||
        frame->depth->image == VK_NULL_HANDLE ||
        (frame->exposure != nullptr &&
         frame->exposure->image == VK_NULL_HANDLE) ||
        (frame->mask != nullptr && frame->mask->image == VK_NULL_HANDLE)) {
        return QSSR_BRIDGE_ERR_INVALID_ARGUMENT;
    }
    if (frame->mask != nullptr) {
        return QSSR_BRIDGE_ERR_UNSUPPORTED_FORMAT;
    }
    alignas(64) uint32_t descOutput[16]{};
    alignas(64) uint32_t descColor[16]{};
    alignas(64) uint32_t descMotion[16]{};
    alignas(64) uint32_t descDepth[16]{};
    alignas(64) uint32_t descExposure[16]{};
    memcpy(descOutput, frame->output->descriptor, sizeof(descOutput));
    memcpy(descColor, frame->color->descriptor, sizeof(descColor));
    memcpy(descMotion, frame->motion->descriptor, sizeof(descMotion));
    memcpy(descDepth, frame->depth->descriptor, sizeof(descDepth));
    const bool haveExposure = frame->exposure != nullptr;
    if (haveExposure) {
        memcpy(descExposure, frame->exposure->descriptor, sizeof(descExposure));
    }
    alignas(64) uint8_t dp[0x80]{};
    put64(dp, 0x00,
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(descOutput)));
    put64(dp, 0x08,
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(descColor)));
    put64(dp, 0x10,
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(descMotion)));
    put64(dp, 0x18,
          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(descDepth)));
    put64(dp, 0x20,
          haveExposure
              ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(descExposure))
              : 0);
    put64(dp, 0x28, 0);
    putFloat(dp, 0x30, frame->preExposure);
    put32(dp, 0x34, frame->renderRect.x);
    put32(dp, 0x38, frame->renderRect.y);
    put32(dp, 0x3c, frame->renderRect.width);
    put32(dp, 0x40, frame->renderRect.height);
    putFloat(dp, 0x44, frame->jitterX);
    putFloat(dp, 0x48, frame->jitterY);
    putFloat(dp, 0x4c, frame->motionVectorScaleX);
    putFloat(dp, 0x50, frame->motionVectorScaleY);
    putFloat(dp, 0x54, frame->motionVectorOffsetX);
    putFloat(dp, 0x58, frame->motionVectorOffsetY);
    putFloat(dp, 0x5c, frame->nearZ);
    putFloat(dp, 0x60, frame->farZ);
    put32(dp, 0x64, 0);
    dp[0x66] = static_cast<uint8_t>(frame->perceptualEncoding);
    dp[0x67] = static_cast<uint8_t>(frame->smallParticleMaskBitMask);
    put32(dp, 0x68, frame->optionFlags);
    putFloat(dp, 0x6c, frame->sharpness);

    (void)vkQueueWaitIdle(bridge->queue);

    memset(bridge->cmdWords, 0, bridge->cmdMapSize);
    AgcCommandBuffer cmd{};
    cmd.bottom = bridge->cmdWords;
    cmd.up = bridge->cmdWords;
    cmd.down = bridge->cmdWords + kCmdBlockWords;
    cmd.top = cmd.down;
    const int32_t dispatchRc =
        bridge->psml.dispatch(bridge->context, &cmd, dp);
    if (dispatchRc != 0) {
        return dispatchRc;
    }
    const uint32_t emitted =
        static_cast<uint32_t>(cmd.up - cmd.bottom);
    if (emittedWords != nullptr) {
        *emittedWords = emitted;
    }
    uint32_t wordCount = 0;
    if (!submitAndWaitMarker(cmd, bridge->cmdWords + kMarkerWordIndex,
                             bridge->markerSequence++, &wordCount)) {
        if (emittedWords != nullptr) {
            *emittedWords = 0;
        }
        return QSSR_BRIDGE_ERR_SUBMIT_FAILED;
    }
    return 0;
}

int32_t qssrBridgeRunSolidSmoke(VkPhysicalDevice physicalDevice,
                                VkDevice device, VkQueue queue,
                                uint32_t queueFamily, uint32_t width,
                                uint32_t height, QssrBridgeTiling tiling,
                                uint32_t colorWord, uint32_t *readbackWord) {
    if (readbackWord != nullptr) {
        *readbackWord = 0;
    }
    QssrBridgeParams params{width, height, 0, nullptr, 0, 0};
    QssrBridge *bridge = nullptr;
    int32_t rc = qssrBridgeCreate(physicalDevice, device, queue, queueFamily,
                                  &params, &bridge);
    if (rc != 0) {
        return rc;
    }
    QssrBridgeImage images[4]{};
    const QssrBridgeRole roles[4] = {
        QSSR_BRIDGE_ROLE_OUTPUT, QSSR_BRIDGE_ROLE_COLOR,
        QSSR_BRIDGE_ROLE_MOTION, QSSR_BRIDGE_ROLE_DEPTH,
    };
    for (int i = 0; i < 4; ++i) {
        QssrBridgeImageDesc desc{roles[i], width, height, tiling,
                                 QSSR_BRIDGE_DESC_FMT_RGBA8, 0};
        rc = qssrBridgeCreateImage(bridge, &desc, &images[i]);
        if (rc != 0) {
            for (int j = 0; j < i; ++j) {
                qssrBridgeDestroyImage(bridge, &images[j]);
            }
            qssrBridgeDestroy(bridge);
            return rc;
        }
    }
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer stageBuffer = VK_NULL_HANDLE;
    VkDeviceMemory stageMemory = VK_NULL_HANDLE;
    void *stagePointer = nullptr;
    const VkDeviceSize frameBytes =
        static_cast<VkDeviceSize>(width) * height * sizeof(uint32_t);
    do {
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queueFamily;
        if (vkCreateCommandPool(device, &poolInfo, nullptr, &pool) !=
            VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        VkCommandBufferAllocateInfo commandInfo{};
        commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        commandInfo.commandPool = pool;
        commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        commandInfo.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &commandInfo, &command) !=
            VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(device, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = frameBytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &bufferInfo, nullptr, &stageBuffer) !=
            VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        VkMemoryRequirements stageReq{};
        vkGetBufferMemoryRequirements(device, stageBuffer, &stageReq);
        uint32_t stageType = 0;
        if (!findMemoryType(physicalDevice, stageReq.memoryTypeBits,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            &stageType)) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        VkMemoryAllocateInfo stageAlloc{};
        stageAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        stageAlloc.allocationSize = stageReq.size;
        stageAlloc.memoryTypeIndex = stageType;
        if (vkAllocateMemory(device, &stageAlloc, nullptr, &stageMemory) !=
                VK_SUCCESS ||
            vkBindBufferMemory(device, stageBuffer, stageMemory, 0) !=
                VK_SUCCESS ||
            vkMapMemory(device, stageMemory, 0, frameBytes, 0, &stagePointer) !=
                VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(command, &begin) != VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        imageBarrier(command, images[1].image, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                     VK_ACCESS_TRANSFER_WRITE_BIT);
        const float alphaByte = (colorWord >> 24) & 0xffu;
        const float blueByte = (colorWord >> 16) & 0xffu;
        const float greenByte = (colorWord >> 8) & 0xffu;
        const float redByte = colorWord & 0xffu;
        const VkClearColorValue clearColor{
            {redByte / 255.0f, greenByte / 255.0f, blueByte / 255.0f,
             alphaByte / 255.0f}};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
                                            1};
        vkCmdClearColorImage(command, images[1].image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColor,
                             1, &range);
        imageBarrier(command, images[1].image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_GENERAL,
                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        imageBarrier(command, images[0].image, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0);
        if (vkEndCommandBuffer(command) != VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        if (vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS ||
            vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) !=
                VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        QssrBridgeFrame frame{};
        qssrBridgeFrameDefaults(&frame, width, height);
        frame.output = &images[0];
        frame.color = &images[1];
        frame.motion = &images[2];
        frame.depth = &images[3];
        uint32_t emitted = 0;
        rc = qssrBridgeDispatch(bridge, &frame, &emitted);
        if (rc != 0) {
            break;
        }
        if (vkResetCommandBuffer(command, 0) != VK_SUCCESS ||
            vkBeginCommandBuffer(command, &begin) != VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        imageBarrier(command, images[0].image, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_ACCESS_SHADER_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(command, images[0].image,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               stageBuffer, 1, &copy);
        if (vkEndCommandBuffer(command) != VK_SUCCESS ||
            vkResetFences(device, 1, &fence) != VK_SUCCESS ||
            vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS ||
            vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) !=
                VK_SUCCESS) {
            rc = QSSR_BRIDGE_ERR_VULKAN;
            break;
        }
        const uint32_t *words = static_cast<const uint32_t *>(stagePointer);
        uint32_t matches = 0;
        const uint32_t pixelCount = width * height;
        for (uint32_t i = 0; i < pixelCount; ++i) {
            if (words[i] == colorWord) {
                ++matches;
            }
        }
        if (readbackWord != nullptr) {
            *readbackWord = words[0];
        }
        if (matches != pixelCount) {
            rc = QSSR_BRIDGE_ERR_DISPATCH_FAILED;
        }
    } while (false);

    if (stagePointer != nullptr) {
        vkUnmapMemory(device, stageMemory);
    }
    if (stageMemory != VK_NULL_HANDLE) {
        vkFreeMemory(device, stageMemory, nullptr);
    }
    if (stageBuffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, stageBuffer, nullptr);
    }
    if (fence != VK_NULL_HANDLE) {
        vkDestroyFence(device, fence, nullptr);
    }
    if (command != VK_NULL_HANDLE && pool != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(device, pool, 1, &command);
    }
    if (pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(device, pool, nullptr);
    }
    for (int i = 3; i >= 0; --i) {
        qssrBridgeDestroyImage(bridge, &images[i]);
    }
    qssrBridgeDestroy(bridge);
    return rc;
}
