/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2022 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "tu_ohos.h"
#include "tu_device.h"
#include "tu_image.h"
#include "tu_entrypoints.h"
#include "vk_queue.h"
#include "vk_util.h"
#include "drm-uapi/drm_fourcc.h"
#include "vk_alloc.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

bool
tu_ohos_supported_format(VkFormat format)
{
   return format == VK_FORMAT_R5G6B5_UNORM_PACK16 ||
          format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_B8G8R8A8_UNORM ||
          format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
}

bool
tu_ohos_valid_handle(const tu_ohos_linear_buffer *buffer)
{
   if (!buffer || buffer->fd < 0 || !buffer->width || !buffer->height ||
       !tu_ohos_supported_format(buffer->format))
      return false;

   const bool nv12 = buffer->format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
   const unsigned bytes_per_pixel = nv12 ? 1 : buffer->format == VK_FORMAT_R5G6B5_UNORM_PACK16 ? 2 : 4;
   if ((nv12 && ((buffer->width | buffer->height) & 1)) ||
       buffer->row_pitch < uint64_t(buffer->width) * bytes_per_pixel ||
       buffer->row_pitch % bytes_per_pixel)
      return false;

   const VkDeviceSize first_plane = VkDeviceSize(buffer->row_pitch) * buffer->height;
   return first_plane <= buffer->size && (!nv12 || first_plane / 2 <= buffer->size - first_plane);
}

VkResult
tu_ohos_bind_layout(tu_device *device, tu_image *image, const tu_ohos_linear_buffer *buffer)
{
   if (!device || !image || !tu_ohos_valid_handle(buffer) || image->vk.format != buffer->format ||
       image->vk.extent.width != buffer->width || image->vk.extent.height != buffer->height ||
       image->vk.extent.depth != 1 || image->vk.array_layers != 1 || image->vk.mip_levels != 1 ||
       image->vk.samples != VK_SAMPLE_COUNT_1_BIT || (image->vk.create_flags & VK_IMAGE_CREATE_PROTECTED_BIT))
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   VkSubresourceLayout planes[2] = {};
   planes[0].rowPitch = buffer->row_pitch;
   planes[0].size = VkDeviceSize(buffer->row_pitch) * buffer->height;
   if (buffer->format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) {
      planes[1].rowPitch = buffer->row_pitch;
      planes[1].offset = planes[0].size;
      planes[1].size = planes[0].size / 2;
   }
   VkResult result = TU_CALLX(device, tu_image_update_layout)(device, image, DRM_FORMAT_MOD_LINEAR, planes);
   if (result != VK_SUCCESS)
      return result;
   return image->total_size <= buffer->size ? VK_SUCCESS : VK_ERROR_INVALID_EXTERNAL_HANDLE;
}

VkResult
tu_ohos_import_image(tu_device *device, tu_image *image, const tu_ohos_linear_buffer *buffer,
                     uint32_t memory_type, const VkAllocationCallbacks *alloc, VkDeviceMemory *memory_out)
{
   if (!memory_out)
      return VK_ERROR_INITIALIZATION_FAILED;
   *memory_out = VK_NULL_HANDLE;
   if (!device || memory_type >= device->physical_device->memory.type_count)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   VkResult result = tu_ohos_bind_layout(device, image, buffer);
   if (result != VK_SUCCESS)
      return result;
   const int fd = fcntl(buffer->fd, F_DUPFD_CLOEXEC, 0);
   if (fd < 0)
      return errno == EMFILE || errno == ENFILE ? VK_ERROR_TOO_MANY_OBJECTS : VK_ERROR_INVALID_EXTERNAL_HANDLE;

   VkMemoryDedicatedAllocateInfo dedicated = {};
   dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
   dedicated.image = tu_image_to_handle(image);
   VkImportMemoryFdInfoKHR imported = {};
   imported.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
   imported.pNext = &dedicated;
   imported.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   imported.fd = fd;
   VkMemoryAllocateInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   info.pNext = &imported;
   info.allocationSize = buffer->size;
   info.memoryTypeIndex = memory_type;

   VkDeviceMemory memory;
   VkDevice vk_device = tu_device_to_handle(device);
   result = tu_AllocateMemory(vk_device, &info, alloc, &memory);
   if (result != VK_SUCCESS) {
      close(fd);
      return result;
   }
   VkBindImageMemoryInfo bind = {};
   bind.sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO;
   bind.image = tu_image_to_handle(image);
   bind.memory = memory;
   result = tu_BindImageMemory2(vk_device, 1, &bind);
   if (result != VK_SUCCESS) {
      tu_FreeMemory(vk_device, memory, alloc);
      return result;
   }
   *memory_out = memory;
   return VK_SUCCESS;
}

/* Explicit sync adapted from Mesa src/vulkan/runtime/vk_android.c. */
VKAPI_ATTR VkResult VKAPI_CALL
tu_ohos_acquire_image(VkDevice _device, int nativeFenceFd,
                      VkSemaphore semaphore, VkFence fence)
{
   VK_FROM_HANDLE(vk_device, device, _device);
   VkResult result = VK_SUCCESS;

   /* From https://source.android.com/devices/graphics/implement-vulkan :
    *
    *    "The driver takes ownership of the fence file descriptor and closes
    *    the fence file descriptor when no longer needed. The driver must do
    *    so even if neither a semaphore or fence object is provided, or even
    *    if vkAcquireImageANDROID fails and returns an error."
    *
    * The Vulkan spec for VkImportFence/SemaphoreFdKHR(), however, requires
    * the file descriptor to be left alone on failure.
    */
   int semaphore_fd = -1, fence_fd = -1;
   if (nativeFenceFd >= 0) {
      if (semaphore != VK_NULL_HANDLE && fence != VK_NULL_HANDLE) {
         /* We have both so we have to import the sync file twice. One of
          * them needs to be a dup.
          */
         semaphore_fd = nativeFenceFd;
         fence_fd = dup(nativeFenceFd);
         if (fence_fd < 0) {
            VkResult err = (errno == EMFILE) ? VK_ERROR_TOO_MANY_OBJECTS :
                                               VK_ERROR_OUT_OF_HOST_MEMORY;
            close(nativeFenceFd);
            return vk_error(device, err);
         }
      } else if (semaphore != VK_NULL_HANDLE) {
         semaphore_fd = nativeFenceFd;
      } else if (fence != VK_NULL_HANDLE) {
         fence_fd = nativeFenceFd;
      } else {
         /* Nothing to import into so we have to close the file */
         close(nativeFenceFd);
      }
   }

   if (semaphore != VK_NULL_HANDLE) {
      const VkImportSemaphoreFdInfoKHR info = {
         .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
         .semaphore = semaphore,
         .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
         .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
         .fd = semaphore_fd,
      };
      result = device->dispatch_table.ImportSemaphoreFdKHR(_device, &info);
      if (result == VK_SUCCESS)
         semaphore_fd = -1; /* The driver took ownership */
   }

   if (result == VK_SUCCESS && fence != VK_NULL_HANDLE) {
      const VkImportFenceFdInfoKHR info = {
         .sType = VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR,
         .fence = fence,
         .flags = VK_FENCE_IMPORT_TEMPORARY_BIT,
         .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
         .fd = fence_fd,
      };
      result = device->dispatch_table.ImportFenceFdKHR(_device, &info);
      if (result == VK_SUCCESS)
         fence_fd = -1; /* The driver took ownership */
   }

   if (semaphore_fd >= 0)
      close(semaphore_fd);
   if (fence_fd >= 0)
      close(fence_fd);

   return result;
}

static VkResult
vk_anb_semaphore_init_once(struct vk_queue *queue, struct vk_device *device)
{
   if (queue->anb_semaphore != VK_NULL_HANDLE)
      return VK_SUCCESS;

   const VkExportSemaphoreCreateInfo export_info = {
      .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
      .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
   };
   const VkSemaphoreCreateInfo create_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
      .pNext = &export_info,
   };
   return device->dispatch_table.CreateSemaphore(vk_device_to_handle(device),
                                                 &create_info, NULL,
                                                 &queue->anb_semaphore);
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_ohos_signal_release(VkQueue _queue, uint32_t waitSemaphoreCount,
                       const VkSemaphore *pWaitSemaphores, int *pNativeFenceFd)
{
   if (!pNativeFenceFd || (waitSemaphoreCount && !pWaitSemaphores))
      return VK_ERROR_INITIALIZATION_FAILED;
   *pNativeFenceFd = -1;

   VK_FROM_HANDLE(vk_queue, queue, _queue);
   struct vk_device *device = queue->base.device;
   VkResult result = VK_SUCCESS;

   STACK_ARRAY(VkPipelineStageFlags, stage_flags, MAX2(1, waitSemaphoreCount));
   for (uint32_t i = 0; i < MAX2(1, waitSemaphoreCount); i++)
      stage_flags[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

   result = vk_anb_semaphore_init_once(queue, device);
   if (result != VK_SUCCESS) {
      STACK_ARRAY_FINISH(stage_flags);
      return result;
   }

   const VkSubmitInfo submit_info = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .waitSemaphoreCount = waitSemaphoreCount,
      .pWaitSemaphores = pWaitSemaphores,
      .pWaitDstStageMask = stage_flags,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &queue->anb_semaphore,
   };
   result = device->dispatch_table.QueueSubmit(_queue, 1, &submit_info,
                                               VK_NULL_HANDLE);
   STACK_ARRAY_FINISH(stage_flags);
   if (result != VK_SUCCESS)
      return result;

   const VkSemaphoreGetFdInfoKHR get_fd = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
      .semaphore = queue->anb_semaphore,
   };
   return device->dispatch_table.GetSemaphoreFdKHR(vk_device_to_handle(device),
                                                   &get_fd, pNativeFenceFd);
}
