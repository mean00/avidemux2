/***************************************************************************
    \file ADM_vkPresenter.cpp
    \brief Window independent Vulkan drawing core, see ADM_vkPresenter.h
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
#include "ADM_default.h"
#include "ADM_image.h"
#include "ADM_vkPresenter.h"

extern "C"
{
#include "libavutil/frame.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_vulkan.h"
#include "libavutil/pixdesc.h"
}

// Generated at build time from the GLSL sources (see admVulkanShaders.cmake)
#include "fullscreen_vert.spv.h"
#include "yuv_2plane_frag.spv.h"
#include "yuv_3plane_frag.spv.h"

#define FENCE_TIMEOUT_NS (1000ULL * 1000ULL * 1000ULL) // 1 s, never block the GUI forever

/**
    \fn yuvCoefficients
*/
void ADM_vkPresenter::yuvCoefficients(int colorSpace, int height, double *kr, double *kb)
{
    switch (colorSpace)
    {
    case ADM_COL_SPC_BT709:
        *kr = 0.2126;
        *kb = 0.0722;
        return;
    case ADM_COL_SPC_FCC:
        *kr = 0.30;
        *kb = 0.11;
        return;
    case ADM_COL_SPC_BT470BG:
    case ADM_COL_SPC_SMPTE170M:
        *kr = 0.299;
        *kb = 0.114;
        return;
    case ADM_COL_SPC_SMPTE240M:
        *kr = 0.212;
        *kb = 0.087;
        return;
    case ADM_COL_SPC_BT2020_NCL:
    case ADM_COL_SPC_BT2020_CL: // constant luminance is not handled, NCL is a close approximation for preview
        *kr = 0.2627;
        *kb = 0.0593;
        return;
    default: // unspecified (or RGB/YCgCo, not meaningful here): guess from the size
        if (height >= 720)
        {
            *kr = 0.2126;
            *kb = 0.0722;
        }
        else
        {
            *kr = 0.299;
            *kb = 0.114;
        }
        return;
    }
}

/**
    \fn buildPushConstants
    \brief Matrix + texture coordinate scaling.
           texW/texH: allocated luma texture size, texCW/texCH: chroma texture size.
*/
void ADM_vkPresenter::buildPushConstants(const admVkColorDesc &c, int visW, int visH, int texW, int texH, int texCW,
                                         int texCH, admVkPushConstants *pc)
{
    double kr, kb;
    yuvCoefficients(c.colorSpace, c.height, &kr, &kb);
    double kg = 1.0 - kr - kb;
    double crR = 2.0 * (1.0 - kr);
    double cbB = 2.0 * (1.0 - kb);
    double cbG = -2.0 * kb * (1.0 - kb) / kg;
    double crG = -2.0 * kr * (1.0 - kr) / kg;

    int bits = c.bits;
    // normalized sample -> integer code value of 'bits' bits
    double toCode;
    if (c.containerBits <= 8)
        toCode = 255.0;
    else
        toCode = 65535.0 / (double)(1 << (c.containerBits - bits)); // MSB aligned (P010/P012) or LSB aligned 16-bit
    double ay, by, ac, bc;
    double unit = (double)(1 << (bits - 8));
    if (c.range == ADM_COL_RANGE_JPEG)
    {
        double maxCode = (double)((1 << bits) - 1);
        ay = toCode / maxCode;
        by = 0.0;
        ac = toCode / maxCode;
        bc = -(double)(1 << (bits - 1)) / maxCode;
    }
    else
    {
        ay = toCode / (219.0 * unit);
        by = -16.0 / 219.0;
        ac = toCode / (224.0 * unit);
        bc = -128.0 / 224.0;
    }
    // rows R,G,B ; columns y, cb, cr, 1
    double m[4][4] = {{ay, 0.0, crR * ac, by + crR * bc},
                      {ay, cbG * ac, crG * ac, by + (cbG + crG) * bc},
                      {ay, cbB * ac, 0.0, by + cbB * bc},
                      {0.0, 0.0, 0.0, 1.0}};
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++)
            pc->yuv2rgb[col * 4 + row] = (float)m[row][col];

    pc->lumaScale[0] = (float)visW / (float)texW;
    pc->lumaScale[1] = (float)visH / (float)texH;
    pc->lumaMax[0] = ((float)visW - 0.5f) / (float)texW;
    pc->lumaMax[1] = ((float)visH - 0.5f) / (float)texH;
    // 4:2:0: chroma covers ceil(vis/2) samples
    float visCW = (float)visW * 0.5f;
    float visCH = (float)visH * 0.5f;
    pc->chromaScale[0] = visCW / (float)texCW;
    pc->chromaScale[1] = visCH / (float)texCH;
    float ox = 0.f, oy = 0.f;
    switch (c.chromaLoc)
    {
    case ADM_CHROMA_LOC_CENTER:
        break;
    case ADM_CHROMA_LOC_TOPLEFT:
        ox = 0.25f;
        oy = 0.25f;
        break;
    case ADM_CHROMA_LOC_TOP:
        oy = 0.25f;
        break;
    case ADM_CHROMA_LOC_BOTTOMLEFT:
        ox = 0.25f;
        oy = -0.25f;
        break;
    case ADM_CHROMA_LOC_BOTTOM:
        oy = -0.25f;
        break;
    default: // left (MPEG-2/H.264 default) and unspecified
        ox = 0.25f;
        break;
    }
    pc->chromaOffset[0] = ox / (float)texCW;
    pc->chromaOffset[1] = oy / (float)texCH;
    pc->chromaMax[0] = ((float)((visW + 1) / 2) - 0.5f) / (float)texCW;
    pc->chromaMax[1] = ((float)((visH + 1) / 2) - 0.5f) / (float)texCH;
}

/**
    \fn ctor
*/
ADM_vkPresenter::ADM_vkPresenter()
{
    initialized = false;
    format = VK_FORMAT_UNDEFINED;
    qf = -1;
    gfxQueue = VK_NULL_HANDLE;
    dev = NULL;
    vk = NULL;
    vert = frag2 = frag3 = VK_NULL_HANDLE;
    dsl = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    pipe2 = pipe3 = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE;
    samplerLinear = samplerNearest = VK_NULL_HANDLE;
    r16Linear = true;
    cmdPool = VK_NULL_HANDLE;
    memset(slots, 0, sizeof(slots));
    current = 0;
    mutableWarned = qfWarned = false;
}

ADM_vkPresenter::~ADM_vkPresenter()
{
    destroy();
}

VkShaderModule ADM_vkPresenter::makeShader(const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = size;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vk->CreateShaderModule(dev->device, &ci, dev->alloc, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

/**
    \fn init
*/
bool ADM_vkPresenter::init(VkFormat targetFmt)
{
    if (initialized)
    {
        if (targetFmt == format)
            return true;
        // Same device, other target format: only the pipelines change
        waitIdle();
        destroyPipelines();
        format = targetFmt;
        if (!createPipelines())
        {
            destroy();
            return false;
        }
        return true;
    }
    dev = admVulkan::getDevice();
    if (!dev)
        return false;
    vk = dev->vk;
    qf = admVulkan::graphicsQueueFamily();
    if (qf < 0)
    {
        ADM_warning("[VkPresenter] No graphics queue\n");
        return false;
    }
    gfxQueue = admVulkan::getQueue(qf, 0);
    if (!gfxQueue)
        return false;
    format = targetFmt;

    // R16 linear filtering is not mandatory: fall back to nearest for 16-bit planes
    VkFormatProperties fp;
    vk->GetPhysicalDeviceFormatProperties(dev->physicalDevice, VK_FORMAT_R16_UNORM, &fp);
    r16Linear = !!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);

    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.f;
    if (vk->CreateSampler(dev->device, &sci, dev->alloc, &samplerLinear) != VK_SUCCESS)
        goto fail;
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    if (vk->CreateSampler(dev->device, &sci, dev->alloc, &samplerNearest) != VK_SUCCESS)
        goto fail;

    {
        VkDescriptorSetLayoutBinding b[3];
        memset(b, 0, sizeof(b));
        for (int i = 0; i < 3; i++)
        {
            b[i].binding = i;
            b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dci.bindingCount = 3;
        dci.pBindings = b;
        if (vk->CreateDescriptorSetLayout(dev->device, &dci, dev->alloc, &dsl) != VK_SUCCESS)
            goto fail;

        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(admVkPushConstants)};
        VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        lci.setLayoutCount = 1;
        lci.pSetLayouts = &dsl;
        lci.pushConstantRangeCount = 1;
        lci.pPushConstantRanges = &pcr;
        if (vk->CreatePipelineLayout(dev->device, &lci, dev->alloc, &layout) != VK_SUCCESS)
            goto fail;

        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * NB_SLOTS};
        VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pci.maxSets = NB_SLOTS;
        pci.poolSizeCount = 1;
        pci.pPoolSizes = &ps;
        if (vk->CreateDescriptorPool(dev->device, &pci, dev->alloc, &pool) != VK_SUCCESS)
            goto fail;

        VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpi.queueFamilyIndex = qf;
        if (vk->CreateCommandPool(dev->device, &cpi, dev->alloc, &cmdPool) != VK_SUCCESS)
            goto fail;

        for (int i = 0; i < NB_SLOTS; i++)
        {
            Slot &s = slots[i];
            VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = cmdPool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            if (vk->AllocateCommandBuffers(dev->device, &cai, &s.cmd) != VK_SUCCESS)
                goto fail;
            VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            if (vk->CreateFence(dev->device, &fci, dev->alloc, &s.fence) != VK_SUCCESS)
                goto fail;
            VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &dsl;
            if (vk->AllocateDescriptorSets(dev->device, &dai, &s.set) != VK_SUCCESS)
                goto fail;
        }
    }
    vert = makeShader(fullscreen_vert, fullscreen_vert_size);
    frag2 = makeShader(yuv_2plane_frag, yuv_2plane_frag_size);
    frag3 = makeShader(yuv_3plane_frag, yuv_3plane_frag_size);
    if (!vert || !frag2 || !frag3)
        goto fail;
    if (!createPipelines())
        goto fail;
    initialized = true;
    current = 0;
    ADM_info("[VkPresenter] Ready, target format %d, queue family %d, R16 linear filtering %d\n", (int)format, qf,
             r16Linear);
    return true;
fail:
    ADM_warning("[VkPresenter] Initialization failed\n");
    initialized = true; // let destroy() clean what was created
    destroy();
    return false;
}

/**
    \fn createPipelines
*/
bool ADM_vkPresenter::createPipelines(void)
{
    VkPipelineShaderStageCreateInfo stages[2];
    memset(stages, 0, sizeof(stages));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba;
    memset(&cba, 0, sizeof(cba));
    cba.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rci.colorAttachmentCount = 1;
    rci.pColorAttachmentFormats = &format;

    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gci.pNext = &rci;
    gci.stageCount = 2;
    gci.pStages = stages;
    gci.pVertexInputState = &vi;
    gci.pInputAssemblyState = &ia;
    gci.pViewportState = &vps;
    gci.pRasterizationState = &rs;
    gci.pMultisampleState = &ms;
    gci.pColorBlendState = &cb;
    gci.pDynamicState = &ds;
    gci.layout = layout;

    stages[1].module = frag2;
    if (vk->CreateGraphicsPipelines(dev->device, VK_NULL_HANDLE, 1, &gci, dev->alloc, &pipe2) != VK_SUCCESS)
        return false;
    stages[1].module = frag3;
    if (vk->CreateGraphicsPipelines(dev->device, VK_NULL_HANDLE, 1, &gci, dev->alloc, &pipe3) != VK_SUCCESS)
        return false;
    return true;
}

void ADM_vkPresenter::destroyPipelines(void)
{
    if (pipe2)
        vk->DestroyPipeline(dev->device, pipe2, dev->alloc);
    if (pipe3)
        vk->DestroyPipeline(dev->device, pipe3, dev->alloc);
    pipe2 = pipe3 = VK_NULL_HANDLE;
}

/**
    \fn releaseSlot
    \brief Drop the frame ref and image views of a slot whose fence has signaled
*/
void ADM_vkPresenter::releaseSlot(Slot &s)
{
    for (int i = 0; i < s.nbViews; i++)
        if (s.views[i])
            vk->DestroyImageView(dev->device, s.views[i], dev->alloc);
    s.nbViews = 0;
    memset(s.views, 0, sizeof(s.views));
    if (s.kept)
        av_frame_free(&s.kept);
}

void ADM_vkPresenter::destroyUpload(Slot &s)
{
    for (int i = 0; i < 3; i++)
    {
        if (s.upView[i])
            vk->DestroyImageView(dev->device, s.upView[i], dev->alloc);
        if (s.up[i])
            vk->DestroyImage(dev->device, s.up[i], dev->alloc);
        if (s.upMem[i])
            vk->FreeMemory(dev->device, s.upMem[i], dev->alloc);
        s.upView[i] = VK_NULL_HANDLE;
        s.up[i] = VK_NULL_HANDLE;
        s.upMem[i] = VK_NULL_HANDLE;
    }
    if (s.mapped)
        vk->UnmapMemory(dev->device, s.stagingMem);
    s.mapped = NULL;
    if (s.staging)
        vk->DestroyBuffer(dev->device, s.staging, dev->alloc);
    if (s.stagingMem)
        vk->FreeMemory(dev->device, s.stagingMem, dev->alloc);
    s.staging = VK_NULL_HANDLE;
    s.stagingMem = VK_NULL_HANDLE;
    s.stagingSize = 0;
    s.upW = s.upH = 0;
}

/**
    \fn destroy
*/
void ADM_vkPresenter::destroy(void)
{
    if (!initialized)
        return;
    waitIdle();
    for (int i = 0; i < NB_SLOTS; i++)
    {
        Slot &s = slots[i];
        releaseSlot(s);
        destroyUpload(s);
        if (s.fence)
            vk->DestroyFence(dev->device, s.fence, dev->alloc);
        if (s.cmd)
            vk->FreeCommandBuffers(dev->device, cmdPool, 1, &s.cmd);
    }
    memset(slots, 0, sizeof(slots));
    destroyPipelines();
    if (vert)
        vk->DestroyShaderModule(dev->device, vert, dev->alloc);
    if (frag2)
        vk->DestroyShaderModule(dev->device, frag2, dev->alloc);
    if (frag3)
        vk->DestroyShaderModule(dev->device, frag3, dev->alloc);
    vert = frag2 = frag3 = VK_NULL_HANDLE;
    if (cmdPool)
        vk->DestroyCommandPool(dev->device, cmdPool, dev->alloc);
    if (pool)
        vk->DestroyDescriptorPool(dev->device, pool, dev->alloc);
    if (layout)
        vk->DestroyPipelineLayout(dev->device, layout, dev->alloc);
    if (dsl)
        vk->DestroyDescriptorSetLayout(dev->device, dsl, dev->alloc);
    if (samplerLinear)
        vk->DestroySampler(dev->device, samplerLinear, dev->alloc);
    if (samplerNearest)
        vk->DestroySampler(dev->device, samplerNearest, dev->alloc);
    cmdPool = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    dsl = VK_NULL_HANDLE;
    samplerLinear = samplerNearest = VK_NULL_HANDLE;
    initialized = false;
}

/**
    \fn waitIdle
*/
bool ADM_vkPresenter::waitIdle(void)
{
    if (!dev)
        return true;
    bool ok = true;
    for (int i = 0; i < NB_SLOTS; i++)
    {
        if (!slots[i].fence)
            continue;
        if (vk->WaitForFences(dev->device, 1, &slots[i].fence, VK_TRUE, 4 * FENCE_TIMEOUT_NS) != VK_SUCCESS)
            ok = false;
    }
    return ok;
}

void ADM_vkPresenter::releaseFrames(void)
{
    for (int i = 0; i < NB_SLOTS; i++)
        if (slots[i].fence && vk->GetFenceStatus(dev->device, slots[i].fence) == VK_SUCCESS)
            releaseSlot(slots[i]);
}

/**
    \fn beginFrame
*/
bool ADM_vkPresenter::beginFrame(void)
{
    if (!initialized)
        return false;
    Slot &s = slots[current];
    VkResult r = vk->WaitForFences(dev->device, 1, &s.fence, VK_TRUE, FENCE_TIMEOUT_NS);
    if (r != VK_SUCCESS)
    {
        ADM_warning("[VkPresenter] Previous frame still in flight (%d), skipping\n", (int)r);
        if (r == VK_ERROR_DEVICE_LOST)
            admVulkan::markLost();
        return false;
    }
    releaseSlot(s);
    return true;
}

/**
    \fn hwPlanes
    \brief Layout of a Vulkan hw image, false if it cannot be drawn
*/
bool ADM_vkPresenter::hwPlanes(ADMImage *pic, int *nbPlanes, int *bits, bool *multiplane)
{
    AVFrame *f = admVulkan::getFrame(pic);
    if (!f)
        return false;
    AVHWFramesContext *hwfc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(hwfc->sw_format);
    if (!d || d->log2_chroma_w != 1 || d->log2_chroma_h != 1 || (d->flags & AV_PIX_FMT_FLAG_RGB))
        return false;
    int planes = av_pix_fmt_count_planes(hwfc->sw_format);
    if (planes != 2 && planes != 3)
        return false;
    AVVkFrame *vkf = (AVVkFrame *)f->data[0];
    int nbImg = 0;
    while (nbImg < AV_NUM_DATA_POINTERS && vkf->img[nbImg])
        nbImg++;
    if (nbImg != 1 && nbImg != planes)
        return false;
    *nbPlanes = planes;
    *bits = d->comp[0].depth;
    *multiplane = (nbImg == 1);
    return true;
}

/**
    \fn needsDownload
*/
bool ADM_vkPresenter::needsDownload(ADMImage *pic)
{
    if (pic->refType == ADM_HW_NONE)
        return false;
    if (pic->refType != ADM_HW_VULKAN)
        return true;
    AVFrame *f = admVulkan::getFrame(pic);
    if (!f)
        return true;
    int planes, bits;
    bool mp;
    if (!hwPlanes(pic, &planes, &bits, &mp))
        return true;
    AVHWFramesContext *hwfc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    AVVulkanFramesContext *vkfc = (AVVulkanFramesContext *)hwfc->hwctx;
    if (hwfc->device_ref->data != NULL)
    {
        AVVulkanDeviceContext *hwdev = (AVVulkanDeviceContext *)((AVHWDeviceContext *)hwfc->device_ref->data)->hwctx;
        if (hwdev->act_dev != dev->device)
            return true; // frame from another device
    }
    if (mp && !(vkfc->img_flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
    {
        // Per-plane views need MUTABLE_FORMAT (a VkSamplerYcbcrConversion path would be needed otherwise)
        if (!mutableWarned)
            ADM_warning("[VkPresenter] Multiplane frames without MUTABLE_FORMAT, downloading instead\n");
        mutableWarned = true;
        return true;
    }
    AVVkFrame *vkf = (AVVkFrame *)f->data[0];
    int nbImg = mp ? 1 : planes;
    for (int i = 0; i < nbImg; i++)
    {
        if (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && (int)vkf->queue_family[i] != qf)
        {
            // Exclusive ownership by another queue family: no release barrier can be recorded from here
            if (!qfWarned)
                ADM_warning("[VkPresenter] Frame owned by queue family %u, downloading instead\n",
                            vkf->queue_family[i]);
            qfWarned = true;
            return true;
        }
    }
    return false;
}

/**
    \fn ensureUpload
*/
bool ADM_vkPresenter::ensureUpload(Slot &s, uint32_t w, uint32_t h)
{
    if (s.up[0] && s.upW == w && s.upH == h)
        return true;
    destroyUpload(s);
    uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    VkDeviceSize ySize = (VkDeviceSize)w * h;
    VkDeviceSize cSize = (VkDeviceSize)cw * ch;
    VkDeviceSize total = ((ySize + 15) & ~15ULL) + 2 * ((cSize + 15) & ~15ULL);

    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = total;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk->CreateBuffer(dev->device, &bci, dev->alloc, &s.staging) != VK_SUCCESS)
        return false;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(dev->device, s.staging, &mr);
    int mt = admVulkan::findMemoryType(mr.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0)
        goto fail;
    {
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        if (vk->AllocateMemory(dev->device, &mai, dev->alloc, &s.stagingMem) != VK_SUCCESS)
            goto fail;
        if (vk->BindBufferMemory(dev->device, s.staging, s.stagingMem, 0) != VK_SUCCESS)
            goto fail;
        void *p = NULL;
        if (vk->MapMemory(dev->device, s.stagingMem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS)
            goto fail;
        s.mapped = (uint8_t *)p;
        s.stagingSize = total;
    }
    for (int i = 0; i < 3; i++)
    {
        VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8_UNORM;
        ici.extent.width = i ? cw : w;
        ici.extent.height = i ? ch : h;
        ici.extent.depth = 1;
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vk->CreateImage(dev->device, &ici, dev->alloc, &s.up[i]) != VK_SUCCESS)
            goto fail;
        VkMemoryRequirements imr;
        vk->GetImageMemoryRequirements(dev->device, s.up[i], &imr);
        int imt = admVulkan::findMemoryType(imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (imt < 0)
            imt = admVulkan::findMemoryType(imr.memoryTypeBits, 0);
        if (imt < 0)
            goto fail;
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = imr.size;
        mai.memoryTypeIndex = imt;
        if (vk->AllocateMemory(dev->device, &mai, dev->alloc, &s.upMem[i]) != VK_SUCCESS)
            goto fail;
        if (vk->BindImageMemory(dev->device, s.up[i], s.upMem[i], 0) != VK_SUCCESS)
            goto fail;
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = s.up[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8_UNORM;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        if (vk->CreateImageView(dev->device, &vci, dev->alloc, &s.upView[i]) != VK_SUCCESS)
            goto fail;
    }
    s.upW = w;
    s.upH = h;
    return true;
fail:
    ADM_warning("[VkPresenter] Cannot allocate upload resources for %ux%u\n", w, h);
    destroyUpload(s);
    return false;
}

static VkImageMemoryBarrier2 imageBarrier(VkImage img, VkImageLayout from, VkImageLayout to,
                                          VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                                          VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess)
{
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = srcStage;
    b.srcAccessMask = srcAccess;
    b.dstStageMask = dstStage;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    return b;
}

/**
    \fn draw
*/
bool ADM_vkPresenter::draw(ADMImage *pic, VkImage target, VkImageView targetView, VkExtent2D extent,
                           VkSemaphore waitAcquire, VkSemaphore signalDone, VkImageLayout finalLayout)
{
    if (!initialized)
        return false;
    Slot &s = slots[current];
    const bool hw = (pic->refType == ADM_HW_VULKAN);
    if (pic->refType != ADM_HW_NONE && !hw)
    {
        ADM_warning("[VkPresenter] Unexpected hw image type %d\n", (int)pic->refType);
        return false;
    }

    admVkPushConstants pc;
    admVkColorDesc cd;
    cd.colorSpace = pic->_colorSpace;
    cd.range = pic->_range;
    cd.chromaLoc = pic->_chromaLoc;
    cd.height = pic->_height;

    AVFrame *f = NULL;
    AVHWFramesContext *hwfc = NULL;
    AVVulkanFramesContext *vkfc = NULL;
    AVVkFrame *vkf = NULL;
    int nbPlanes = 3, bits = 8, nbImg = 0;
    bool multiplane = false;
    VkSampler sampler = samplerLinear;

    if (hw)
    {
        f = admVulkan::getFrame(pic);
        if (!f || !hwPlanes(pic, &nbPlanes, &bits, &multiplane))
            return false;
        hwfc = (AVHWFramesContext *)f->hw_frames_ctx->data;
        vkfc = (AVVulkanFramesContext *)hwfc->hwctx;
        vkf = (AVVkFrame *)f->data[0];
        nbImg = multiplane ? 1 : nbPlanes;
        cd.bits = bits;
        cd.containerBits = bits > 8 ? 16 : 8;
        if (bits > 8 && !r16Linear)
            sampler = samplerNearest;
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(hwfc->sw_format);
        // P010/P012 are MSB aligned (shift > 0), yuv420p10 etc. LSB aligned
        if (bits > 8 && d->comp[0].shift == 0)
            cd.containerBits = bits; // LSB aligned: code = sample * 65535 / 2^(16-bits) * ... handled as 'bits' container
        VkFormat f8[3] = {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8_UNORM};
        VkFormat f16[3] = {VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16_UNORM};
        VkFormat *pf = bits > 8 ? f16 : f8;
        if (nbPlanes == 3)
        {
            pf[1] = pf[0];
            pf[2] = pf[0];
        }
        static const VkImageAspectFlagBits planeAspect[3] = {VK_IMAGE_ASPECT_PLANE_0_BIT, VK_IMAGE_ASPECT_PLANE_1_BIT,
                                                             VK_IMAGE_ASPECT_PLANE_2_BIT};
        for (int p = 0; p < nbPlanes; p++)
        {
            VkImageViewUsageCreateInfo uci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
            uci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
            VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.pNext = &uci;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.subresourceRange.levelCount = 1;
            vci.subresourceRange.layerCount = 1;
            if (multiplane)
            {
                vci.image = vkf->img[0];
                vci.format = pf[p];
                vci.subresourceRange.aspectMask = planeAspect[p];
            }
            else
            {
                vci.image = vkf->img[p];
                vci.format = (vkfc->format[p] != VK_FORMAT_UNDEFINED) ? vkfc->format[p] : pf[p];
                vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            }
            if (vk->CreateImageView(dev->device, &vci, dev->alloc, &s.views[p]) != VK_SUCCESS)
            {
                ADM_warning("[VkPresenter] Cannot create view for plane %d\n", p);
                s.nbViews = p;
                releaseSlot(s);
                return false;
            }
            s.nbViews = p + 1;
        }
        int texW = hwfc->width, texH = hwfc->height;
        buildPushConstants(cd, f->width, f->height, texW, texH, (texW + 1) / 2, (texH + 1) / 2, &pc);
    }
    else
    {
        uint32_t w = pic->GetWidth(PLANAR_Y), h = pic->GetHeight(PLANAR_Y);
        if (!ensureUpload(s, w, h))
            return false;
        uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        VkDeviceSize ySize = ((VkDeviceSize)w * h + 15) & ~15ULL;
        VkDeviceSize cSize = ((VkDeviceSize)cw * ch + 15) & ~15ULL;
        // binding 0 = Y, 1 = Cb (U), 2 = Cr (V)
        ADM_PLANE order[3] = {PLANAR_Y, PLANAR_U, PLANAR_V};
        VkDeviceSize offs[3] = {0, ySize, ySize + cSize};
        for (int p = 0; p < 3; p++)
        {
            uint8_t *src = pic->GetReadPtr(order[p]);
            int pitch = pic->GetPitch(order[p]);
            uint32_t pw = p ? cw : w, ph = p ? ch : h;
            uint32_t srcW = pic->GetWidth(order[p]), srcH = pic->GetHeight(order[p]);
            uint8_t *dst = s.mapped + offs[p];
            for (uint32_t y = 0; y < ph; y++)
            {
                uint32_t sy = y < srcH ? y : srcH - 1;
                uint32_t n = pw < srcW ? pw : srcW;
                memcpy(dst + (size_t)y * pw, src + (size_t)sy * pitch, n);
                if (n < pw)
                    memset(dst + (size_t)y * pw + n, dst[(size_t)y * pw + n - 1], pw - n);
            }
            s.views[p] = VK_NULL_HANDLE; // upload views belong to the slot, not released per frame
        }
        s.nbViews = 0;
        cd.bits = 8;
        cd.containerBits = 8;
        buildPushConstants(cd, w, h, w, h, cw, ch, &pc);
    }

    // Descriptors
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet wr[3];
    int nbBind = hw ? nbPlanes : 3;
    for (int p = 0; p < nbBind; p++)
    {
        ii[p].sampler = sampler;
        ii[p].imageView = hw ? s.views[p] : s.upView[p];
        ii[p].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = s.set;
        w.dstBinding = p;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &ii[p];
        wr[p] = w;
    }
    vk->UpdateDescriptorSets(dev->device, nbBind, wr, 0, NULL);

    // Lock the frame for the whole record + submit: its layout/semaphore value must not change meanwhile
    if (hw)
        vkfc->lock_frame(hwfc, vkf);

    vk->ResetCommandBuffer(s.cmd, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk->BeginCommandBuffer(s.cmd, &bi);

    VkImageMemoryBarrier2 bars[4];
    int nbBars = 0;
    if (hw)
    {
        for (int i = 0; i < nbImg; i++)
        {
            bars[nbBars] = imageBarrier(vkf->img[i], vkf->layout[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, vkf->access[i],
                                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            nbBars++;
        }
    }
    else
    {
        VkImageMemoryBarrier2 up[3];
        for (int p = 0; p < 3; p++)
            up[p] = imageBarrier(s.up[p], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COPY_BIT,
                                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 3;
        di.pImageMemoryBarriers = up;
        vk->CmdPipelineBarrier2(s.cmd, &di);
        uint32_t w = s.upW, h = s.upH, cw = (w + 1) / 2, ch = (h + 1) / 2;
        VkDeviceSize ySize = ((VkDeviceSize)w * h + 15) & ~15ULL;
        VkDeviceSize cSize = ((VkDeviceSize)cw * ch + 15) & ~15ULL;
        VkDeviceSize offs[3] = {0, ySize, ySize + cSize};
        for (int p = 0; p < 3; p++)
        {
            VkBufferImageCopy c;
            memset(&c, 0, sizeof(c));
            c.bufferOffset = offs[p];
            c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            c.imageSubresource.layerCount = 1;
            c.imageExtent.width = p ? cw : w;
            c.imageExtent.height = p ? ch : h;
            c.imageExtent.depth = 1;
            vk->CmdCopyBufferToImage(s.cmd, s.staging, s.up[p], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        for (int p = 0; p < 3; p++)
        {
            bars[nbBars++] = imageBarrier(s.up[p], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                                          VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
    }
    // Target: content discarded
    bars[nbBars++] = imageBarrier(target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    {
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = nbBars;
        di.pImageMemoryBarriers = bars;
        vk->CmdPipelineBarrier2(s.cmd, &di);
    }

    VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    att.imageView = targetView;
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.clearValue.color.float32[3] = 1.f;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &att;
    vk->CmdBeginRendering(s.cmd, &ri);
    VkViewport vp = {0.f, 0.f, (float)extent.width, (float)extent.height, 0.f, 1.f};
    VkRect2D sc = {{0, 0}, extent};
    vk->CmdSetViewport(s.cmd, 0, 1, &vp);
    vk->CmdSetScissor(s.cmd, 0, 1, &sc);
    vk->CmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, (hw && nbPlanes == 2) ? pipe2 : pipe3);
    vk->CmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &s.set, 0, NULL);
    vk->CmdPushConstants(s.cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
    vk->CmdDraw(s.cmd, 3, 1, 0, 0);
    vk->CmdEndRendering(s.cmd);

    {
        VkImageMemoryBarrier2 fb;
        if (finalLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
            fb = imageBarrier(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, finalLayout,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_NONE, 0);
        else
            fb = imageBarrier(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, finalLayout,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                              VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT);
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &fb;
        vk->CmdPipelineBarrier2(s.cmd, &di);
    }
    vk->EndCommandBuffer(s.cmd);

    // Submit
    VkSemaphoreSubmitInfo waits[4], signals[4];
    int nbWait = 0, nbSignal = 0;
    memset(waits, 0, sizeof(waits));
    memset(signals, 0, sizeof(signals));
    if (waitAcquire)
    {
        waits[nbWait].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waits[nbWait].semaphore = waitAcquire;
        waits[nbWait].stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        nbWait++;
    }
    if (signalDone)
    {
        signals[nbSignal].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        signals[nbSignal].semaphore = signalDone;
        signals[nbSignal].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        nbSignal++;
    }
    if (hw)
    {
        for (int i = 0; i < nbImg; i++)
        {
            waits[nbWait].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            waits[nbWait].semaphore = vkf->sem[i];
            waits[nbWait].value = vkf->sem_value[i];
            waits[nbWait].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            nbWait++;
            signals[nbSignal].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            signals[nbSignal].semaphore = vkf->sem[i];
            signals[nbSignal].value = vkf->sem_value[i] + 1;
            signals[nbSignal].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            nbSignal++;
        }
    }
    VkCommandBufferSubmitInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = s.cmd;
    VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = nbWait;
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = nbSignal;
    si.pSignalSemaphoreInfos = signals;

    vk->ResetFences(dev->device, 1, &s.fence);
    admVulkan::lockQueue(qf, 0);
    VkResult r = vk->QueueSubmit2(gfxQueue, 1, &si, s.fence);
    admVulkan::unlockQueue(qf, 0);
    if (r == VK_SUCCESS && hw)
    {
        for (int i = 0; i < nbImg; i++)
        {
            vkf->sem_value[i]++;
            vkf->layout[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkf->access[i] = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        }
    }
    if (hw)
        vkfc->unlock_frame(hwfc, vkf);
    if (r != VK_SUCCESS)
    {
        ADM_warning("[VkPresenter] vkQueueSubmit2 failed (%d)\n", (int)r);
        if (r == VK_ERROR_DEVICE_LOST)
            admVulkan::markLost();
        // The fence is unsignaled and nothing will signal it: recreate it signaled
        vk->DestroyFence(dev->device, s.fence, dev->alloc);
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        s.fence = VK_NULL_HANDLE;
        vk->CreateFence(dev->device, &fci, dev->alloc, &s.fence);
        releaseSlot(s);
        return false;
    }
    if (hw)
    {
        s.kept = av_frame_alloc();
        if (s.kept)
            av_frame_ref(s.kept, f); // keep the image out of the pool until our fence signals
    }
    current = (current + 1) % NB_SLOTS;
    return true;
}
// EOF
