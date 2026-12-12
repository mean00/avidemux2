/***************************************************************************
    \file ADM_coreVulkanToneMap.cpp
    \brief Decoded Vulkan frame -> 8 bit YUV420P Vulkan frame, HDR tone mapped

    The Vulkan decoder hands over 8 bit YV12 images. This converter turns a
    decoded NV12 / P010 / P012 frame into a new AV_PIX_FMT_VULKAN frame with
    sw_format YUV420P (one R8 image per plane), on the GPU:
      - 8 bit sources are copied,
      - 10/12 bit SDR sources (or tone mapping disabled) are reduced to 8 bit
        exactly like swscale's unscaled planar copy (what the software path does),
      - HDR (PQ / HLG) sources are tone mapped with the settings of the software
        tone mapper (ADMToneMapperConfig) and its algorithm at High quality,
        whatever the quality setting: the colour mapping is evaluated for
        every pixel (no 3D LUT, nothing rebuilt on the CPU per frame). See
        ADM_coreVulkanToneMapCore.cpp (host side) and shaders/tm.comp.
    The result can be displayed in place by the Vulkan renderer or downloaded
    by the existing YUV420P download path.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <string.h>
#include <vector>
#include "ADM_default.h"
#include "ADM_image.h"
#include "ADM_coreVulkan_internal.h"

#ifdef ADM_VK_FRAME_CONVERTER // built with a shader compiler
#include "ADM_coreVulkanToneMapCore.h"
#include "tm_comp.spv.h"

extern "C"
{
#include "libavutil/frame.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_vulkan.h"
#include "libavutil/pixdesc.h"
}

/**
    \struct admVkTmParams
    \brief Must match ParamsBuf in shaders/tm.comp (std430, all 4 byte scalars)
*/
struct admVkTmParams
{
    uint32_t w, h, cw, ch;
    uint32_t bits, readShift, mode, flags;
    float yScale, yOffset, cScale, cOffset;
    float crR, cbG, crG, cbB;
    int32_t hBase0, hBase1, vBase0, vBase1;
    float hW[12];
    float vW[12];
    uint32_t dec, mw, mh, blocksX;
    float lumaSpace0, lumaSpace1, lumaSpace2, hlgMax;
    float spaceMat[9];
    float hlgGamma, hlgLift, texMax;
    float lumaSrc0, lumaSrc1, lumaSrc2;
    uint32_t pitchY;
    uint32_t pitchC;
    uint32_t offU, offV;
    uint32_t ditherShift;
    // colour mapping
    uint32_t toneMode;
    float fastMat[9], rgb2lms[9], lms2rgbSrc[9], lms2rgbOut[9];
    float mclip, mNorm;
    float linA, linB, linC, linD;
    float inMin, inMax;
    float flare, kneeIn, invKneeGain, film, exposure;
    float gMinLuma, gMaxLuma;
    float dstAInv, dstB;
    float toneLut[admVkTm::TONE_LUT_SIZE];
};
static_assert(sizeof(admVkTmParams) == (126 + admVkTm::TONE_LUT_SIZE) * 4, "admVkTmParams must match tm.comp");

/**
    \struct admVkTmTables
    \brief Must match Tables in shaders/tm.comp
*/
struct admVkTmTables
{
    float bn[4096];
    float pqEotf[admVkTm::FAST_LUT_SIZE + 2];
    float pqInvLog[admVkTm::LOGPQ_SIZE + 1];
    float pqInvZero;
    uint32_t dith[128];
};

enum
{
    MODE_COPY8 = 0,
    MODE_DITHER = 1,
    MODE_TONEMAP = 2
};
enum
{
    FLAG_HIST = 1,
    FLAG_PQ = 2,
    FLAG_MAST = 4,
    FLAG_FULLRANGE = 8,
    FLAG_TONE = 16,
    FLAG_GAMUT = 32
};
enum
{
    NB_BINDINGS = 7,
    CONVERT_WG = 8,
    PEAK_WG = admVkTm::WG_SIZE
};

// swscale_unscaled.c, dithers[1] (10 -> 8 bit) and dithers[3] (12 -> 8 bit)
static const uint8_t swsDither2[8][8] = {
    {1, 2, 1, 2, 1, 2, 1, 2}, {3, 0, 3, 0, 3, 0, 3, 0}, {1, 2, 1, 2, 1, 2, 1, 2}, {3, 0, 3, 0, 3, 0, 3, 0},
    {1, 2, 1, 2, 1, 2, 1, 2}, {3, 0, 3, 0, 3, 0, 3, 0}, {1, 2, 1, 2, 1, 2, 1, 2}, {3, 0, 3, 0, 3, 0, 3, 0},
};
static const uint8_t swsDither4[8][8] = {
    {4, 8, 7, 11, 4, 8, 7, 11}, {12, 0, 15, 3, 12, 0, 15, 3}, {6, 10, 5, 9, 6, 10, 5, 9},
    {14, 2, 13, 1, 14, 2, 13, 1}, {4, 8, 7, 11, 4, 8, 7, 11}, {12, 0, 15, 3, 12, 0, 15, 3},
    {6, 10, 5, 9, 6, 10, 5, 9},   {14, 2, 13, 1, 14, 2, 13, 1},
};

/**
    \struct admVkBuf
*/
struct admVkBuf
{
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    VkDeviceSize size;
};

/**
    \class admVkFrameConverter
*/
class admVkFrameConverter
{
  public:
    admVkFrameConverter();
    ~admVkFrameConverter();
    bool init(void);
    bool convert(AVFrame *in, const ADMImage *tags, AVFrame *out, bool *toneMapped);

  private:
    const admVkDevice *dev;
    const admVkFuncs *vk;
    VkDevice device;
    int qf;
    VkQueue queue;
    VkShaderModule shader;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipeConvert, pipePeak;
    VkSampler sampler;
    VkDescriptorPool descPool;
    VkDescriptorSet descSet;
    VkCommandPool cmdPool;
    VkCommandBuffer cmd;
    VkFence fence;
    admVkBuf params, tables, gamut, gamutStaging, peak, outBuf;
    AVBufferRef *outFrames;
    int outW, outH;
    void *outDevice;
    admVkTm::Core core;
    uint64_t gamutSerial; ///< of the gamut LUT in 'gamut'

    bool failed;

    bool createBuffer(admVkBuf &b, VkDeviceSize size, VkBufferUsageFlags usage, bool host);
    void destroyBuffer(admVkBuf &b);
    bool ensureOutFrames(AVBufferRef *deviceRef, int w, int h);
    bool submit(int nbWait, AVVkFrame *const *frames, const int *nbImgs, VkResult *result);
    void release(void);
};

admVkFrameConverter::admVkFrameConverter()
{
    dev = NULL;
    vk = NULL;
    device = VK_NULL_HANDLE;
    qf = -1;
    queue = VK_NULL_HANDLE;
    shader = VK_NULL_HANDLE;
    dsl = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    pipeConvert = pipePeak = VK_NULL_HANDLE;
    sampler = VK_NULL_HANDLE;
    descPool = VK_NULL_HANDLE;
    descSet = VK_NULL_HANDLE;
    cmdPool = VK_NULL_HANDLE;
    cmd = VK_NULL_HANDLE;
    fence = VK_NULL_HANDLE;
    memset(&params, 0, sizeof(params));
    memset(&tables, 0, sizeof(tables));
    memset(&gamut, 0, sizeof(gamut));
    memset(&gamutStaging, 0, sizeof(gamutStaging));
    memset(&peak, 0, sizeof(peak));
    memset(&outBuf, 0, sizeof(outBuf));
    outFrames = NULL;
    outW = outH = 0;
    outDevice = NULL;
    gamutSerial = 0;
    failed = false;
}

admVkFrameConverter::~admVkFrameConverter()
{
    release();
}

void admVkFrameConverter::release(void)
{
    av_buffer_unref(&outFrames);
    if (!vk)
        return;
    if (fence)
        vk->WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
    destroyBuffer(params);
    destroyBuffer(tables);
    destroyBuffer(gamut);
    destroyBuffer(gamutStaging);
    destroyBuffer(peak);
    destroyBuffer(outBuf);
    if (fence)
        vk->DestroyFence(device, fence, NULL);
    if (cmdPool)
        vk->DestroyCommandPool(device, cmdPool, NULL);
    if (descPool)
        vk->DestroyDescriptorPool(device, descPool, NULL);
    if (sampler)
        vk->DestroySampler(device, sampler, NULL);
    if (pipeConvert)
        vk->DestroyPipeline(device, pipeConvert, NULL);
    if (pipePeak)
        vk->DestroyPipeline(device, pipePeak, NULL);
    if (layout)
        vk->DestroyPipelineLayout(device, layout, NULL);
    if (dsl)
        vk->DestroyDescriptorSetLayout(device, dsl, NULL);
    if (shader)
        vk->DestroyShaderModule(device, shader, NULL);
    fence = VK_NULL_HANDLE;
    cmdPool = VK_NULL_HANDLE;
    descPool = VK_NULL_HANDLE;
    sampler = VK_NULL_HANDLE;
    pipeConvert = pipePeak = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    dsl = VK_NULL_HANDLE;
    shader = VK_NULL_HANDLE;
    vk = NULL;
}

bool admVkFrameConverter::createBuffer(admVkBuf &b, VkDeviceSize size, VkBufferUsageFlags usage, bool host)
{
    destroyBuffer(b);
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk->CreateBuffer(device, &bci, NULL, &b.buf) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req;
    vk->GetBufferMemoryRequirements(device, b.buf, &req);
    int type;
    if (host)
        type = admVulkan::findMemoryType(req.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    else
    {
        type = admVulkan::findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type < 0)
            type = admVulkan::findMemoryType(req.memoryTypeBits, 0);
    }
    if (type < 0)
    {
        vk->DestroyBuffer(device, b.buf, NULL);
        b.buf = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (vk->AllocateMemory(device, &mai, NULL, &b.mem) != VK_SUCCESS)
    {
        vk->DestroyBuffer(device, b.buf, NULL);
        b.buf = VK_NULL_HANDLE;
        return false;
    }
    if (vk->BindBufferMemory(device, b.buf, b.mem, 0) != VK_SUCCESS ||
        (host && vk->MapMemory(device, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map) != VK_SUCCESS))
    {
        destroyBuffer(b);
        return false;
    }
    b.size = size;
    return true;
}

void admVkFrameConverter::destroyBuffer(admVkBuf &b)
{
    if (b.map)
        vk->UnmapMemory(device, b.mem);
    if (b.buf)
        vk->DestroyBuffer(device, b.buf, NULL);
    if (b.mem)
        vk->FreeMemory(device, b.mem, NULL);
    memset(&b, 0, sizeof(b));
}

/**
    \fn init
*/
bool admVkFrameConverter::init(void)
{
    dev = admVulkan::getDevice();
    if (!dev || !dev->vk || !dev->vk->CreateComputePipelines || !dev->vk->CmdDispatch)
        return false;
    vk = dev->vk;
    device = dev->device;
    qf = admVulkan::graphicsQueueFamily();
    if (qf < 0)
        return false;
    if (vk->GetPhysicalDeviceQueueFamilyProperties)
    {
        uint32_t n = 0;
        vk->GetPhysicalDeviceQueueFamilyProperties(dev->physicalDevice, &n, NULL);
        std::vector<VkQueueFamilyProperties> props(n);
        vk->GetPhysicalDeviceQueueFamilyProperties(dev->physicalDevice, &n, props.data());
        if ((uint32_t)qf >= n || !(props[qf].queueFlags & VK_QUEUE_COMPUTE_BIT))
        {
            ADM_warning("[Vulkan] Queue family %d has no compute, no GPU frame conversion\n", qf);
            return false;
        }
    }
    queue = admVulkan::getQueue(qf, 0);
    if (!queue)
        return false;

    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = tm_comp_size;
    smci.pCode = tm_comp;
    if (vk->CreateShaderModule(device, &smci, NULL, &shader) != VK_SUCCESS)
        return false;

    VkDescriptorSetLayoutBinding binds[NB_BINDINGS];
    memset(binds, 0, sizeof(binds));
    for (int i = 0; i < NB_BINDINGS; i++)
    {
        binds[i].binding = i;
        binds[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dlci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = NB_BINDINGS;
    dlci.pBindings = binds;
    if (vk->CreateDescriptorSetLayout(device, &dlci, NULL, &dsl) != VK_SUCCESS)
        return false;
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &dsl;
    if (vk->CreatePipelineLayout(device, &plci, NULL, &layout) != VK_SUCCESS)
        return false;

    for (int pass = 0; pass < 2; pass++)
    {
        uint32_t spec[3] = {(uint32_t)pass, (uint32_t)(pass ? PEAK_WG : CONVERT_WG),
                            (uint32_t)(pass ? PEAK_WG : CONVERT_WG)};
        VkSpecializationMapEntry me[3];
        for (int i = 0; i < 3; i++)
        {
            me[i].constantID = i;
            me[i].offset = i * 4;
            me[i].size = 4;
        }
        VkSpecializationInfo si = {3, me, sizeof(spec), spec};
        VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = shader;
        cpci.stage.pName = "main";
        cpci.stage.pSpecializationInfo = &si;
        cpci.layout = layout;
        if (vk->CreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, pass ? &pipePeak : &pipeConvert) !=
            VK_SUCCESS)
            return false;
    }

    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vk->CreateSampler(device, &sci, NULL, &sampler) != VK_SUCCESS)
        return false;

    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NB_BINDINGS - 2}};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = ps;
    if (vk->CreateDescriptorPool(device, &dpci, NULL, &descPool) != VK_SUCCESS)
        return false;
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &dsl;
    if (vk->AllocateDescriptorSets(device, &dsai, &descSet) != VK_SUCCESS)
        return false;

    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = qf;
    if (vk->CreateCommandPool(device, &cpci, NULL, &cmdPool) != VK_SUCCESS)
        return false;
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vk->AllocateCommandBuffers(device, &cbai, &cmd) != VK_SUCCESS)
        return false;
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(device, &fci, NULL, &fence) != VK_SUCCESS)
        return false;

    const VkBufferUsageFlags ssbo = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (!createBuffer(params, sizeof(admVkTmParams), ssbo, true) ||
        !createBuffer(tables, sizeof(admVkTmTables), ssbo, true) ||
        !createBuffer(gamut, (VkDeviceSize)admVkTm::GAMUT_LUT_FLOATS * 4, ssbo | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      false) ||
        !createBuffer(peak, 64 * 4 + 6 * 4 * 1024, ssbo, true))
        return false;

    // Static tables
    admVkTmTables *t = (admVkTmTables *)tables.map;
    memset(t, 0, sizeof(*t));
    memcpy(t->bn, admVkTm::Core::blueNoise(), sizeof(t->bn));
    memcpy(t->pqEotf, admVkTm::Core::fastPqEotfTable(), sizeof(t->pqEotf));
    memcpy(t->pqInvLog, admVkTm::Core::fastPqInvLogTable(), sizeof(t->pqInvLog));
    t->pqInvZero = admVkTm::Core::fastPqInvZero();
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
        {
            t->dith[y * 8 + x] = swsDither2[y][x];
            t->dith[64 + y * 8 + x] = swsDither4[y][x];
        }
    return true;
}

/**
    \fn ensureOutFrames
    \brief Pool of YUV420P frames, one R8 image per plane
*/
bool admVkFrameConverter::ensureOutFrames(AVBufferRef *deviceRef, int w, int h)
{
    if (outFrames && outW == w && outH == h && outDevice == (void *)deviceRef->data)
        return true;
    av_buffer_unref(&outFrames);
    AVBufferRef *ref = av_hwframe_ctx_alloc(deviceRef);
    if (!ref)
        return false;
    AVHWFramesContext *fc = (AVHWFramesContext *)ref->data;
    AVVulkanFramesContext *vfc = (AVVulkanFramesContext *)fc->hwctx;
    fc->format = AV_PIX_FMT_VULKAN;
    fc->sw_format = AV_PIX_FMT_YUV420P;
    fc->width = w;
    fc->height = h;
    vfc->tiling = VK_IMAGE_TILING_OPTIMAL;
    vfc->usage = (VkImageUsageFlagBits)(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    vfc->flags = (AVVkFrameFlags)(vfc->flags | AV_VK_FRAME_FLAG_DISABLE_MULTIPLANE);
    int r = av_hwframe_ctx_init(ref);
    if (r < 0)
    {
        char er[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_make_error_string(er, AV_ERROR_MAX_STRING_SIZE, r);
        ADM_warning("[Vulkan] Cannot create the YUV420P frames context (%s)\n", er);
        av_buffer_unref(&ref);
        return false;
    }
    outFrames = ref;
    outW = w;
    outH = h;
    outDevice = (void *)deviceRef->data;
    return true;
}

/**
    \fn submit
    \brief Submit cmd waiting on / signalling the timeline semaphores of the frames, wait for it
*/
bool admVkFrameConverter::submit(int nbFrames, AVVkFrame *const *frames, const int *nbImgs, VkResult *result)
{
    VkSemaphoreSubmitInfo waits[6], signals[6];
    int n = 0;
    for (int f = 0; f < nbFrames; f++)
        for (int i = 0; i < nbImgs[f]; i++)
        {
            VkSemaphoreSubmitInfo s = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            s.semaphore = frames[f]->sem[i];
            s.value = frames[f]->sem_value[i];
            s.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            waits[n] = s;
            s.value++;
            signals[n] = s;
            n++;
        }
    VkCommandBufferSubmitInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = n;
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = n;
    si.pSignalSemaphoreInfos = signals;
    vk->ResetFences(device, 1, &fence);
    admVulkan::lockQueue(qf, 0);
    VkResult r = vk->QueueSubmit2(queue, 1, &si, fence);
    admVulkan::unlockQueue(qf, 0);
    *result = r;
    if (r != VK_SUCCESS)
        return false;
    for (int f = 0; f < nbFrames; f++)
        for (int i = 0; i < nbImgs[f]; i++)
            frames[f]->sem_value[i]++;
    return true;
}

/**
    \fn imageBarrier
*/
static VkImageMemoryBarrier2 imageBarrier(VkImage img, VkImageLayout oldLayout, VkAccessFlags2 srcAccess,
                                          VkImageLayout newLayout, VkPipelineStageFlags2 dstStage,
                                          VkAccessFlags2 dstAccess)
{
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = srcAccess;
    b.dstStageMask = dstStage;
    b.dstAccessMask = dstAccess;
    b.oldLayout = oldLayout;
    b.newLayout = newLayout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    return b;
}

/**
    \fn convert
*/
bool admVkFrameConverter::convert(AVFrame *in, const ADMImage *tags, AVFrame *out, bool *toneMapped)
{
    *toneMapped = false;
    if (failed || !in || in->format != AV_PIX_FMT_VULKAN || !in->hw_frames_ctx || !in->data[0])
        return false;
    AVHWFramesContext *hwfc = (AVHWFramesContext *)in->hw_frames_ctx->data;
    AVVulkanFramesContext *vkfc = (AVVulkanFramesContext *)hwfc->hwctx;
    AVVulkanDeviceContext *hwdev = (AVVulkanDeviceContext *)hwfc->device_ctx->hwctx;
    if (hwdev->act_dev != device)
        return false;
    int bits, texMax;
    VkFormat lumaFmt, chromaFmt;
    switch (hwfc->sw_format)
    {
    case AV_PIX_FMT_NV12:
        bits = 8;
        texMax = 255;
        lumaFmt = VK_FORMAT_R8_UNORM;
        chromaFmt = VK_FORMAT_R8G8_UNORM;
        break;
    case AV_PIX_FMT_P010:
    case AV_PIX_FMT_P012:
        bits = hwfc->sw_format == AV_PIX_FMT_P010 ? 10 : 12;
        texMax = 65535;
        lumaFmt = VK_FORMAT_R16_UNORM;
        chromaFmt = VK_FORMAT_R16G16_UNORM;
        break;
    default:
        return false;
    }
    AVVkFrame *vkf = (AVVkFrame *)in->data[0];
    int nbImg = 0;
    while (nbImg < AV_NUM_DATA_POINTERS && vkf->img[nbImg])
        nbImg++;
    if (nbImg != 1 && nbImg != 2)
        return false;
    const bool multiplane = (nbImg == 1);
    if (multiplane && !(vkfc->img_flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
        return false;
    // A 4:2:0 multi-planar image of odd size has a chroma plane of floor(size / 2): the last chroma
    // column / row would read as 0. Decoders allocate even (coded) sizes, the frame size is the crop.
    if (multiplane && ((hwfc->width & 1) || (hwfc->height & 1)))
        return false;
    if (!(vkfc->usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return false;
    for (int i = 0; i < nbImg; i++)
        if (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && (int)vkf->queue_family[i] != qf)
            return false;
    const int w = in->width, h = in->height;
    if (w <= 0 || h <= 0 || w > hwfc->width || h > hwfc->height)
        return false;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (!ensureOutFrames(hwfc->device_ref, w, h))
        return false;

    // Mode and per frame parameters
    admVkTmParams *pr = (admVkTmParams *)params.map;
    memset(pr, 0, sizeof(*pr));
    pr->w = w;
    pr->h = h;
    pr->cw = cw;
    pr->ch = ch;
    pr->bits = bits;
    pr->readShift = bits == 8 ? 0 : 16 - bits; // P010/P012 are MSB aligned
    pr->texMax = (float)texMax;
    pr->ditherShift = bits - 8;
    if (tags && tags->_range == ADM_COL_RANGE_JPEG)
        pr->flags |= FLAG_FULLRANGE;
    admVkTm::FrameSetup fs;
    memset(&fs, 0, sizeof(fs));
    bool tm = false;
    if (bits == 8)
        pr->mode = MODE_COPY8;
    else if (tags && core.beginFrame(tags, bits, w, h, &fs))
        tm = true;
    else
        pr->mode = MODE_DITHER;
    if (tm)
    {
        pr->mode = MODE_TONEMAP;
        pr->yScale = fs.yScale;
        pr->yOffset = fs.yOffset;
        pr->cScale = fs.cScale;
        pr->cOffset = fs.cOffset;
        pr->crR = fs.crR;
        pr->cbG = fs.cbG;
        pr->crG = fs.crG;
        pr->cbB = fs.cbB;
        pr->hBase0 = fs.hBase[0];
        pr->hBase1 = fs.hBase[1];
        pr->vBase0 = fs.vBase[0];
        pr->vBase1 = fs.vBase[1];
        for (int i = 0; i < 2; i++)
            for (int t = 0; t < 6; t++)
            {
                pr->hW[i * 6 + t] = fs.hW[i][t];
                pr->vW[i * 6 + t] = fs.vW[i][t];
            }
        if (fs.isPQ)
            pr->flags |= FLAG_PQ;
        if (fs.mast)
            pr->flags |= FLAG_MAST;
        for (int i = 0; i < 9; i++)
            pr->spaceMat[i] = fs.spaceMat[i];
        pr->lumaSrc0 = fs.lumaSrc[0];
        pr->lumaSrc1 = fs.lumaSrc[1];
        pr->lumaSrc2 = fs.lumaSrc[2];
        pr->hlgMax = fs.hlgMax;
        pr->hlgGamma = fs.hlgGamma;
        pr->hlgLift = fs.hlgLift;
        if (fs.detect)
        {
            pr->dec = fs.dec;
            pr->mw = fs.mw;
            pr->mh = fs.mh;
            pr->blocksX = (fs.mw + PEAK_WG - 1) / PEAK_WG;
            if (fs.histogram)
                pr->flags |= FLAG_HIST;
            pr->lumaSpace0 = fs.lumaSpace[0];
            pr->lumaSpace1 = fs.lumaSpace[1];
            pr->lumaSpace2 = fs.lumaSpace[2];
        }
    }

    // Output layout in the staging buffer: rows of 8 (luma) / 4 (chroma) byte multiples
    const uint32_t pitchY = ((w + 7) & ~7);
    const uint32_t pitchC = ((cw + 7) & ~7); // blocks write 4 chroma bytes at a time
    const VkDeviceSize sizeY = (VkDeviceSize)pitchY * ((h + 1) & ~1);
    const VkDeviceSize sizeC = (VkDeviceSize)pitchC * ch;
    const VkDeviceSize outSize = sizeY + 2 * sizeC;
    pr->pitchY = pitchY / 4;
    pr->pitchC = pitchC / 4;
    pr->offU = (uint32_t)(sizeY / 4);
    pr->offV = (uint32_t)((sizeY + sizeC) / 4);
    if (outBuf.size < outSize &&
        !createBuffer(outBuf, outSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false))
        return false;
    const uint32_t blocksY = fs.detect ? (fs.mh + PEAK_WG - 1) / PEAK_WG : 0;
    const VkDeviceSize peakSize = 64 * 4 + (VkDeviceSize)pr->blocksX * blocksY * 6 * 4;
    if (fs.detect && peak.size < peakSize &&
        !createBuffer(peak, peakSize + 6 * 4 * 1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true))
        return false;

    // Plane views of the source
    VkImageView views[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    for (int p = 0; p < 2; p++)
    {
        VkImageViewUsageCreateInfo uci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        uci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.pNext = &uci;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = p ? chromaFmt : lumaFmt;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        if (multiplane)
        {
            vci.image = vkf->img[0];
            vci.subresourceRange.aspectMask = p ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT;
        }
        else
        {
            vci.image = vkf->img[p];
            vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        }
        if (vk->CreateImageView(device, &vci, NULL, &views[p]) != VK_SUCCESS)
        {
            if (views[0])
                vk->DestroyImageView(device, views[0], NULL);
            return false;
        }
    }

    // Descriptors
    {
        VkDescriptorImageInfo ii[2];
        for (int p = 0; p < 2; p++)
        {
            ii[p].sampler = sampler;
            ii[p].imageView = views[p];
            ii[p].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        VkDescriptorBufferInfo bi[NB_BINDINGS - 2] = {{params.buf, 0, VK_WHOLE_SIZE},
                                                      {gamut.buf, 0, VK_WHOLE_SIZE},
                                                      {tables.buf, 0, VK_WHOLE_SIZE},
                                        {outBuf.buf, 0, VK_WHOLE_SIZE}, {peak.buf, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet wr[NB_BINDINGS];
        for (int i = 0; i < NB_BINDINGS; i++)
        {
            VkWriteDescriptorSet x = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            x.dstSet = descSet;
            x.dstBinding = i;
            x.descriptorCount = 1;
            if (i < 2)
            {
                x.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                x.pImageInfo = &ii[i];
            }
            else
            {
                x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                x.pBufferInfo = &bi[i - 2];
            }
            wr[i] = x;
        }
        vk->UpdateDescriptorSets(device, NB_BINDINGS, wr, 0, NULL);
    }

    bool ok = false;
    VkResult vr = VK_SUCCESS;
    AVFrame *outFrame = NULL;
    do
    {
        VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        //------------------------------------------------------------------
        // Peak measurement
        //------------------------------------------------------------------
        if (fs.detect)
        {
            memset(peak.map, 0, 64 * 4);
            vkfc->lock_frame(hwfc, vkf);
            vk->ResetCommandBuffer(cmd, 0);
            vk->BeginCommandBuffer(cmd, &cbbi);
            VkImageMemoryBarrier2 bars[2];
            for (int i = 0; i < nbImg; i++)
                bars[i] = imageBarrier(vkf->img[i], vkf->layout[i], vkf->access[i],
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = nbImg;
            di.pImageMemoryBarriers = bars;
            vk->CmdPipelineBarrier2(cmd, &di);
            vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipePeak);
            vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &descSet, 0, NULL);
            vk->CmdDispatch(cmd, pr->blocksX, blocksY, 1);
            VkMemoryBarrier2 hb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            hb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            hb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            hb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            hb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            VkDependencyInfo hdi = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            hdi.memoryBarrierCount = 1;
            hdi.pMemoryBarriers = &hb;
            vk->CmdPipelineBarrier2(cmd, &hdi);
            vk->EndCommandBuffer(cmd);
            AVVkFrame *frames[1] = {vkf};
            int nbs[1] = {nbImg};
            bool sent = submit(1, frames, nbs, &vr);
            if (sent)
                for (int i = 0; i < nbImg; i++)
                {
                    vkf->layout[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    vkf->access[i] = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                }
            vkfc->unlock_frame(hwfc, vkf);
            if (!sent)
                break;
            vr = vk->WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
            if (vr != VK_SUCCESS)
                break;
            const uint32_t *pk = (const uint32_t *)peak.map;
            core.submitPeak((const admVkTm::WgRecord *)(pk + 64), pr->blocksX * blocksY,
                            fs.histogram ? pk : NULL);
        }

        //------------------------------------------------------------------
        // Colour mapping of the frame
        //------------------------------------------------------------------
        bool uploadGamut = false;
        if (tm)
        {
            admVkTm::MapParams mp;
            if (!core.finishFrame(&mp))
                break;
            if (mp.needTone)
                pr->flags |= FLAG_TONE;
            if (mp.needGamut)
            {
                pr->flags |= FLAG_GAMUT;
                if (mp.gamutSerial != gamutSerial)
                {
                    const VkDeviceSize gsize = (VkDeviceSize)admVkTm::GAMUT_LUT_FLOATS * 4;
                    if (!gamutStaging.buf &&
                        !createBuffer(gamutStaging, gsize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true))
                        break;
                    memcpy(gamutStaging.map, mp.gamutLut, gsize);
                    uploadGamut = true;
                    gamutSerial = mp.gamutSerial;
                }
            }
            pr->toneMode = mp.toneMode;
            memcpy(pr->fastMat, mp.fastMat, sizeof(pr->fastMat));
            memcpy(pr->rgb2lms, mp.rgb2lms, sizeof(pr->rgb2lms));
            memcpy(pr->lms2rgbSrc, mp.lms2rgbSrc, sizeof(pr->lms2rgbSrc));
            memcpy(pr->lms2rgbOut, mp.lms2rgbOut, sizeof(pr->lms2rgbOut));
            pr->mclip = mp.mclip;
            pr->mNorm = mp.mNorm;
            pr->linA = mp.linA;
            pr->linB = mp.linB;
            pr->linC = mp.linC;
            pr->linD = mp.linD;
            pr->inMin = mp.inMin;
            pr->inMax = mp.inMax;
            pr->flare = mp.flare;
            pr->kneeIn = mp.kneeIn;
            pr->invKneeGain = mp.invKneeGain;
            pr->film = mp.film;
            pr->exposure = mp.exposure;
            pr->gMinLuma = mp.gMinLuma;
            pr->gMaxLuma = mp.gMaxLuma;
            pr->dstAInv = mp.dstAInv;
            pr->dstB = mp.dstB;
            memcpy(pr->toneLut, mp.toneLut, sizeof(pr->toneLut));
            *toneMapped = true;
        }

        //------------------------------------------------------------------
        // Conversion into the staging buffer, then into the YUV420P frame
        //------------------------------------------------------------------
        outFrame = av_frame_alloc();
        if (!outFrame || av_hwframe_get_buffer(outFrames, outFrame, 0) < 0)
            break;
        AVHWFramesContext *ofc = (AVHWFramesContext *)outFrames->data;
        AVVulkanFramesContext *ovfc = (AVVulkanFramesContext *)ofc->hwctx;
        AVVkFrame *ovk = (AVVkFrame *)outFrame->data[0];
        int oImg = 0;
        while (oImg < AV_NUM_DATA_POINTERS && ovk->img[oImg])
            oImg++;
        if (oImg != 3)
        {
            ADM_warning("[Vulkan] YUV420P frames with %d images, expected 3\n", oImg);
            failed = true;
            break;
        }

        vkfc->lock_frame(hwfc, vkf);
        ovfc->lock_frame(ofc, ovk);
        vk->ResetCommandBuffer(cmd, 0);
        vk->BeginCommandBuffer(cmd, &cbbi);
        VkImageMemoryBarrier2 bars[5];
        int nb = 0;
        for (int i = 0; i < nbImg; i++)
            bars[nb++] = imageBarrier(vkf->img[i], vkf->layout[i], vkf->access[i],
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        for (int i = 0; i < 3; i++)
            bars[nb++] = imageBarrier(ovk->img[i], VK_IMAGE_LAYOUT_UNDEFINED, ovk->access[i],
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = nb;
        di.pImageMemoryBarriers = bars;
        vk->CmdPipelineBarrier2(cmd, &di);

        if (uploadGamut) // new gamut LUT: staging -> device local
        {
            VkBufferCopy bc = {0, 0, (VkDeviceSize)admVkTm::GAMUT_LUT_FLOATS * 4};
            vk->CmdCopyBuffer(cmd, gamutStaging.buf, gamut.buf, 1, &bc);
            VkBufferMemoryBarrier2 gb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            gb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            gb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            gb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            gb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
            gb.srcQueueFamilyIndex = gb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            gb.buffer = gamut.buf;
            gb.size = VK_WHOLE_SIZE;
            VkDependencyInfo gdi = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            gdi.bufferMemoryBarrierCount = 1;
            gdi.pBufferMemoryBarriers = &gb;
            vk->CmdPipelineBarrier2(cmd, &gdi);
        }

        vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeConvert);
        vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &descSet, 0, NULL);
        const uint32_t bx = (w + 7) / 8, by = (h + 1) / 2;
        vk->CmdDispatch(cmd, (bx + CONVERT_WG - 1) / CONVERT_WG, (by + CONVERT_WG - 1) / CONVERT_WG, 1);

        VkBufferMemoryBarrier2 bb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        bb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        bb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        bb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        bb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = outBuf.buf;
        bb.size = VK_WHOLE_SIZE;
        VkDependencyInfo bdi = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        bdi.bufferMemoryBarrierCount = 1;
        bdi.pBufferMemoryBarriers = &bb;
        vk->CmdPipelineBarrier2(cmd, &bdi);

        for (int p = 0; p < 3; p++)
        {
            VkBufferImageCopy r = {};
            r.bufferOffset = p == 0 ? 0 : (p == 1 ? sizeY : sizeY + sizeC);
            r.bufferRowLength = p ? pitchC : pitchY;
            r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            r.imageSubresource.layerCount = 1;
            r.imageExtent.width = p ? cw : w;
            r.imageExtent.height = p ? ch : h;
            r.imageExtent.depth = 1;
            vk->CmdCopyBufferToImage(cmd, outBuf.buf, ovk->img[p], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        }
        vk->EndCommandBuffer(cmd);

        AVVkFrame *frames[2] = {vkf, ovk};
        int nbs[2] = {nbImg, 3};
        bool sent = submit(2, frames, nbs, &vr);
        if (sent)
        {
            for (int i = 0; i < nbImg; i++)
            {
                vkf->layout[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                vkf->access[i] = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            }
            for (int i = 0; i < 3; i++)
            {
                ovk->layout[i] = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                ovk->access[i] = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            }
        }
        ovfc->unlock_frame(ofc, ovk);
        vkfc->unlock_frame(hwfc, vkf);
        if (!sent)
            break;
        // Synchronous: the parameter, LUT and staging buffers are reused by the next frame
        vr = vk->WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        if (vr != VK_SUCCESS)
            break;
        ok = true;
    } while (0);

    vk->DestroyImageView(device, views[0], NULL);
    vk->DestroyImageView(device, views[1], NULL);
    if (vr == VK_ERROR_DEVICE_LOST)
    {
        ADM_error("[Vulkan] Device lost during frame conversion\n");
        admVulkan::markLost();
        failed = true;
    }
    if (!ok)
    {
        if (vr != VK_SUCCESS)
            ADM_warning("[Vulkan] Frame conversion failed (%d)\n", (int)vr);
        av_frame_free(&outFrame);
        *toneMapped = false;
        return false;
    }
    av_frame_unref(out);
    av_frame_move_ref(out, outFrame);
    av_frame_free(&outFrame);
    out->width = w;
    out->height = h;
    return true;
}

namespace admVulkan
{
/**
    \fn createFrameConverter
*/
admVkFrameConverter *createFrameConverter(void)
{
    if (!isOperational())
        return NULL;
    admVkFrameConverter *c = new admVkFrameConverter;
    if (!c->init())
    {
        ADM_warning("[Vulkan] Cannot set up the GPU frame converter\n");
        delete c;
        return NULL;
    }
    return c;
}

void destroyFrameConverter(admVkFrameConverter *c)
{
    delete c;
}

bool convertFrame(admVkFrameConverter *c, AVFrame *in, const ADMImage *tags, AVFrame *out, bool *toneMapped)
{
    if (!c)
        return false;
    return c->convert(in, tags, out, toneMapped);
}
} // namespace admVulkan

#else // no shader compiler: no GPU conversion, the decoder downloads instead

namespace admVulkan
{
admVkFrameConverter *createFrameConverter(void)
{
    return NULL;
}
void destroyFrameConverter(admVkFrameConverter *c)
{
    (void)c;
}
bool convertFrame(admVkFrameConverter *c, AVFrame *in, const ADMImage *tags, AVFrame *out, bool *toneMapped)
{
    (void)c;
    (void)in;
    (void)tags;
    (void)out;
    *toneMapped = false;
    return false;
}
} // namespace admVulkan
#endif
// EOF
