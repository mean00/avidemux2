/***************************************************************************
    \file ADM_coreVulkanFilter.h
    \brief Run a compute shader over a picture on the shared Vulkan device

    admVkComputeFilter is the building block for GPU video filters. It takes
    any ADMImage and turns it into a new YUV420P Vulkan frame:
      - an ADM_HW_VULKAN image with sw_format YUV420P on the shared device is
        sampled in place, so decoder -> filters -> renderer never leaves the GPU,
      - a software YV12 image is uploaded through a staging buffer,
      - anything else (other hw refs, frames that cannot be sampled in place)
        is downloaded first, then uploaded.
    The result is attached to the destination image as an ADM_HW_VULKAN ref, or
    downloaded into it when the caller wants a software image.
    Processing is synchronous: one submit and one fence wait per call.

    This header does not need vulkan.h.

    Shader contract (GLSL, compiled to SPIR-V by the caller, e.g. ADM_VULKAN_SHADERS):

        #version 450
        layout(local_size_x_id = 0, local_size_y_id = 1) in;    // 16 x 16
        layout(set = 0, binding = 0) uniform sampler2D inY;    // input planes, R8, sizes in the header
        layout(set = 0, binding = 1) uniform sampler2D inU;
        layout(set = 0, binding = 2) uniform sampler2D inV;
        layout(set = 0, binding = 3) uniform writeonly image2D outPlane; // R8, the plane being written
        layout(push_constant) uniform Push {
            int plane;            // 0 = Y, 1 = U, 2 = V
            int inW, inH;         // size of this plane in the input
            int outW, outH;       // size of this plane in the output
            int fullRange;        // 1 if the picture is full (JPEG) range
            int lumaInW, lumaInH; // luma size of the input
            // ... the caller's parameters, at most ADM_VK_FILTER_MAX_PARAMS bytes (std430 rules)
        } pc;

    The shader is dispatched once per output plane over outW x outH invocations
    (rounded up to the work group). Every input plane may be read whatever plane
    is written. Chroma planes are (w + 1) / 2 x (h + 1) / 2. The sampler is
    linear or nearest (see create), with CLAMP_TO_EDGE and normalized coordinates;
    texelFetch reads exact texels. See src/shaders/filter_template.comp.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ADM_coreVulkan_export.h"

class ADMImage;
class admVkComputeFilterImpl;

/// Size of the push constant header every filter shader starts with
#define ADM_VK_FILTER_HEADER_SIZE 32
/// Maximum size of the caller's parameters after the header
#define ADM_VK_FILTER_MAX_PARAMS 96
/// Work group size (specialization constants 0 and 1)
#define ADM_VK_FILTER_WG 16

/**
    \class admVkComputeFilter
    \brief One compute shader applied plane by plane. Not thread-safe: one instance per filter.
*/
class ADM_COREVULKAN6_EXPORT admVkComputeFilter
{
  public:
    /// spirv/bytes: the compiled shader. paramSize: bytes of parameters passed to process (<= ADM_VK_FILTER_MAX_PARAMS).
    /// linearSampler: bilinear sampling with texture(), else nearest. name: for the log.
    /// Returns NULL if Vulkan cannot run filters (see admVulkan::canComputeFilter) or the setup failed.
    static admVkComputeFilter *create(const uint32_t *spirv, size_t bytes, uint32_t paramSize, bool linearSampler,
                                      const char *name);
    ~admVkComputeFilter();

    /// Filter src into dst. The output size is dst's size. params: paramSize bytes (may be NULL if paramSize is 0).
    /// dst gets the frame info of src (PTS, flags, colour tags) and either an ADM_HW_VULKAN ref to the
    /// result or, with wantSoftware, the result itself. src may be downloaded in place if it is a hw ref
    /// that cannot be used on the GPU. Returns false on failure; dst is then unchanged.
    bool process(ADMImage *src, ADMImage *dst, const void *params, bool wantSoftware = false);

    /// Time spent in the last successful process(), in ms: upload (CPU copy into the staging buffer),
    /// GPU (record, submit and wait, the upload copy included) and download (wantSoftware only).
    void lastTimings(double *uploadMs, double *gpuMs, double *downloadMs);

  private:
    explicit admVkComputeFilter(admVkComputeFilterImpl *impl);
    admVkComputeFilter(const admVkComputeFilter &);
    admVkComputeFilter &operator=(const admVkComputeFilter &);
    admVkComputeFilterImpl *impl;
};

namespace admVulkan
{
/// The shared device can run compute filters: compute on the graphics queue family,
/// R8 storage images, storage image writes without format. Calls init().
ADM_COREVULKAN6_EXPORT bool canComputeFilter(void);
} // namespace admVulkan
// EOF
