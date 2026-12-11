/* SPDX-License-Identifier: MIT */
#ifndef TU_OHOS_H
#define TU_OHOS_H

#include <stdint.h>
#include <vulkan/vulkan.h>

struct tu_device;
struct tu_image;

/* Fill from the public SDK in the integrating platform layer. Do not cast a
 * vendor native-buffer handle to this structure. */
struct tu_ohos_linear_buffer {
   int fd;
   VkFormat format;
   uint32_t width, height, row_pitch;
   VkDeviceSize size;
};

bool tu_ohos_supported_format(VkFormat format);
bool tu_ohos_valid_handle(const tu_ohos_linear_buffer *buffer);
VkResult tu_ohos_bind_layout(tu_device *device, tu_image *image,
                             const tu_ohos_linear_buffer *buffer);
/* The caller owns the input FD and the returned VkDeviceMemory, and selects
 * a compatible memory type using the image and external FD requirements. */
VkResult tu_ohos_import_image(tu_device *device, tu_image *image,
                             const tu_ohos_linear_buffer *buffer,
                             uint32_t memory_type, const VkAllocationCallbacks *alloc,
                             VkDeviceMemory *memory_out);

/* Consumes native_fence even when the import fails. */
VkResult tu_ohos_acquire_image(VkDevice device, int native_fence,
                              VkSemaphore semaphore, VkFence fence);
VkResult tu_ohos_signal_release(VkQueue queue, uint32_t wait_count,
                                const VkSemaphore *wait_semaphores, int *native_fence);

#endif
