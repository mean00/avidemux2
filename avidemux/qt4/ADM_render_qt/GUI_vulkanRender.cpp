/***************************************************************************
    copyright            : (C) 2026
    brief                : Cross-platform Vulkan video renderer (Win/macOS/Linux)
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#include <cstring>
#include <mutex>
#include <vector>

#include <QEvent>
#include <QMetaObject>
#include <QVulkanDeviceFunctions>
#include <QVulkanFunctions>
#include <QVulkanInstance>
#include <QVulkanWindow>
#include <QWidget>

#include "ADM_default.h"
#include "ADM_qtx.h"
#include "GUI_vulkanRender.h"
#include "GUI_vulkanShaders.h"

namespace
{

struct PlaneTexture
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct StagingBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

class AdmVulkanWindow;

/**
 * \class AdmVulkanRenderer
 * \brief QVulkanWindowRenderer uploading YV12 planes and drawing a fullscreen quad.
 */
class AdmVulkanRenderer : public QVulkanWindowRenderer
{
  public:
    AdmVulkanRenderer(AdmVulkanWindow *win, uint32_t w, uint32_t h);
    ~AdmVulkanRenderer() override = default;

    void initResources() override;
    void initSwapChainResources() override;
    void releaseSwapChainResources() override;
    void releaseResources() override;
    void startNextFrame() override;

  private:
    bool createPlaneTexture(PlaneTexture &tex, uint32_t w, uint32_t h);
    void destroyPlaneTexture(PlaneTexture &tex);
    bool createStagingBuffers(VkDeviceSize size);
    void destroyStagingBuffers();
    bool createDescriptors();
    bool createPipeline();
    uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties);
    void transitionImage(VkCommandBuffer cb, VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                         VkAccessFlags srcAccess, VkAccessFlags dstAccess, VkPipelineStageFlags srcStage,
                         VkPipelineStageFlags dstStage);

    AdmVulkanWindow *m_window;
    QVulkanDeviceFunctions *m_df = nullptr;
    uint32_t m_width;
    uint32_t m_height;

    PlaneTexture m_texY;
    PlaneTexture m_texU;
    PlaneTexture m_texV;
    VkSampler m_sampler = VK_NULL_HANDLE;

    std::vector<StagingBuffer> m_staging;

    VkDescriptorSetLayout m_descLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_descPool = VK_NULL_HANDLE;
    VkDescriptorSet m_descSet = VK_NULL_HANDLE;

    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
    VkPipelineCache m_pipelineCache = VK_NULL_HANDLE;

    bool m_ready = false;
    bool m_texturesInitialized = false;
};

/**
 * \class AdmVulkanWindow
 * \brief QVulkanWindow subclass holding the latest packed YV12 frame.
 */
class AdmVulkanWindow : public QVulkanWindow
{
  public:
    AdmVulkanWindow(uint32_t w, uint32_t h) : m_imgWidth(w), m_imgHeight(h)
    {
        setFlags(QVulkanWindow::PersistentResources);
    }

    QVulkanWindowRenderer *createRenderer() override
    {
        return new AdmVulkanRenderer(this, m_imgWidth, m_imgHeight);
    }

    void updateFrame(ADMImage *pic)
    {
        if (!pic)
            return;

        pic->shrinkColorRange();

        int pitches[3];
        uint8_t *planes[3];
        pic->GetPitches(pitches);
        pic->GetReadPlanes(planes);

        const uint32_t yW = m_imgWidth;
        const uint32_t yH = m_imgHeight;
        const uint32_t uvW = yW / 2;
        const uint32_t uvH = yH / 2;
        const size_t ySize = (size_t)yW * yH;
        const size_t uvSize = (size_t)uvW * uvH;
        const size_t total = ySize + 2 * uvSize;

        {
            std::lock_guard<std::mutex> guard(m_mutex);
            if (m_frameData.size() != total)
                m_frameData.resize(total);

            uint8_t *dst = m_frameData.data();
            // Copy Y
            for (uint32_t row = 0; row < yH; ++row)
                std::memcpy(dst + row * yW, planes[0] + row * pitches[0], yW);
            dst += ySize;
            // YV12: planes[2] is U, planes[1] is V (matching SDL3/OpenGL)
            for (uint32_t row = 0; row < uvH; ++row)
                std::memcpy(dst + row * uvW, planes[2] + row * pitches[2], uvW);
            dst += uvSize;
            for (uint32_t row = 0; row < uvH; ++row)
                std::memcpy(dst + row * uvW, planes[1] + row * pitches[1], uvW);

            m_hasFrame = true;
            m_dirty = true;
            static bool loggedFirst = false;
            if (!loggedFirst)
            {
                loggedFirst = true;
                ADM_info("[Vulkan] First updateFrame (%ux%u), exposed=%d, winSize=%dx%d\n", m_imgWidth, m_imgHeight,
                         (int)isExposed(), width(), height());
            }
        }
        QMetaObject::invokeMethod(this, [this]() { requestUpdate(); }, Qt::QueuedConnection);
    }

    bool consumeFrame(std::vector<uint8_t> &out, bool &hasFrame)
    {
        std::lock_guard<std::mutex> guard(m_mutex);
        hasFrame = m_hasFrame;
        if (!m_dirty)
            return false;
        out = m_frameData;
        m_dirty = false;
        return true;
    }

  private:
    uint32_t m_imgWidth;
    uint32_t m_imgHeight;
    std::mutex m_mutex;
    std::vector<uint8_t> m_frameData;
    bool m_hasFrame = false;
    bool m_dirty = false;
};

AdmVulkanRenderer::AdmVulkanRenderer(AdmVulkanWindow *win, uint32_t w, uint32_t h)
    : m_window(win), m_width(w), m_height(h)
{
}

uint32_t AdmVulkanRenderer::findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties)
{
    VkPhysicalDeviceMemoryProperties memProps{};
    m_window->vulkanInstance()->functions()->vkGetPhysicalDeviceMemoryProperties(m_window->physicalDevice(), &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
    {
        if ((typeFilter & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & properties) == properties)
            return i;
    }
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
    {
        if (typeFilter & (1u << i))
            return i;
    }
    return 0;
}

bool AdmVulkanRenderer::createPlaneTexture(PlaneTexture &tex, uint32_t w, uint32_t h)
{
    VkDevice dev = m_window->device();
    tex.width = w;
    tex.height = h;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = VK_FORMAT_R8_UNORM;
    imgInfo.extent = {w, h, 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkResult res = m_df->vkCreateImage(dev, &imgInfo, nullptr, &tex.image);
    if (res != VK_SUCCESS)
    {
        ADM_warning("[Vulkan] vkCreateImage failed (%d)\n", (int)res);
        return false;
    }

    VkMemoryRequirements memReq{};
    m_df->vkGetImageMemoryRequirements(dev, tex.image, &memReq);

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = findMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    res = m_df->vkAllocateMemory(dev, &allocInfo, nullptr, &tex.memory);
    if (res != VK_SUCCESS)
    {
        ADM_warning("[Vulkan] vkAllocateMemory (image) failed (%d)\n", (int)res);
        return false;
    }

    res = m_df->vkBindImageMemory(dev, tex.image, tex.memory, 0);
    if (res != VK_SUCCESS)
    {
        ADM_warning("[Vulkan] vkBindImageMemory failed (%d)\n", (int)res);
        return false;
    }

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = tex.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8_UNORM;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;

    res = m_df->vkCreateImageView(dev, &viewInfo, nullptr, &tex.view);
    if (res != VK_SUCCESS)
        ADM_warning("[Vulkan] vkCreateImageView failed (%d)\n", (int)res);
    return res == VK_SUCCESS;
}

void AdmVulkanRenderer::destroyPlaneTexture(PlaneTexture &tex)
{
    VkDevice dev = m_window->device();
    if (tex.view != VK_NULL_HANDLE)
        m_df->vkDestroyImageView(dev, tex.view, nullptr);
    if (tex.image != VK_NULL_HANDLE)
        m_df->vkDestroyImage(dev, tex.image, nullptr);
    if (tex.memory != VK_NULL_HANDLE)
        m_df->vkFreeMemory(dev, tex.memory, nullptr);
    tex = PlaneTexture{};
}

bool AdmVulkanRenderer::createStagingBuffers(VkDeviceSize size)
{
    VkDevice dev = m_window->device();
    const int count = m_window->concurrentFrameCount();
    m_staging.resize(count);

    for (int i = 0; i < count; ++i)
    {
        m_staging[i].size = size;
        VkBufferCreateInfo bufInfo{};
        bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufInfo.size = size;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if (m_df->vkCreateBuffer(dev, &bufInfo, nullptr, &m_staging[i].buffer) != VK_SUCCESS)
            return false;

        VkMemoryRequirements memReq{};
        m_df->vkGetBufferMemoryRequirements(dev, m_staging[i].buffer, &memReq);

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = memReq.size;
        allocInfo.memoryTypeIndex = findMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

        if (m_df->vkAllocateMemory(dev, &allocInfo, nullptr, &m_staging[i].memory) != VK_SUCCESS)
            return false;

        if (m_df->vkBindBufferMemory(dev, m_staging[i].buffer, m_staging[i].memory, 0) != VK_SUCCESS)
            return false;
    }
    return true;
}

void AdmVulkanRenderer::destroyStagingBuffers()
{
    VkDevice dev = m_window->device();
    for (auto &sb : m_staging)
    {
        if (sb.buffer != VK_NULL_HANDLE)
            m_df->vkDestroyBuffer(dev, sb.buffer, nullptr);
        if (sb.memory != VK_NULL_HANDLE)
            m_df->vkFreeMemory(dev, sb.memory, nullptr);
    }
    m_staging.clear();
}

bool AdmVulkanRenderer::createDescriptors()
{
    VkDevice dev = m_window->device();

    VkDescriptorSetLayoutBinding bindings[3]{};
    for (uint32_t i = 0; i < 3; ++i)
    {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }

    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 3;
    layoutInfo.pBindings = bindings;

    if (m_df->vkCreateDescriptorSetLayout(dev, &layoutInfo, nullptr, &m_descLayout) != VK_SUCCESS)
        return false;

    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;

    if (m_df->vkCreateDescriptorPool(dev, &poolInfo, nullptr, &m_descPool) != VK_SUCCESS)
        return false;

    VkDescriptorSetAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocInfo.descriptorPool = m_descPool;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &m_descLayout;

    if (m_df->vkAllocateDescriptorSets(dev, &allocInfo, &m_descSet) != VK_SUCCESS)
        return false;

    VkDescriptorImageInfo imgInfos[3]{
        {m_sampler, m_texY.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {m_sampler, m_texU.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {m_sampler, m_texV.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };

    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i)
    {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = m_descSet;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &imgInfos[i];
    }
    m_df->vkUpdateDescriptorSets(dev, 3, writes, 0, nullptr);
    return true;
}

bool AdmVulkanRenderer::createPipeline()
{
    VkDevice dev = m_window->device();

    VkPipelineLayoutCreateInfo plInfo{};
    plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &m_descLayout;

    if (m_df->vkCreatePipelineLayout(dev, &plInfo, nullptr, &m_pipelineLayout) != VK_SUCCESS)
        return false;

    VkShaderModule vertMod = VK_NULL_HANDLE;
    VkShaderModule fragMod = VK_NULL_HANDLE;

    VkShaderModuleCreateInfo vertInfo{};
    vertInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vertInfo.codeSize = sizeof(kVulkanVertSpv);
    vertInfo.pCode = kVulkanVertSpv;

    VkShaderModuleCreateInfo fragInfo{};
    fragInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    fragInfo.codeSize = sizeof(kVulkanFragSpv);
    fragInfo.pCode = kVulkanFragSpv;

    if (m_df->vkCreateShaderModule(dev, &vertInfo, nullptr, &vertMod) != VK_SUCCESS ||
        m_df->vkCreateShaderModule(dev, &fragInfo, nullptr, &fragMod) != VK_SUCCESS)
    {
        if (vertMod != VK_NULL_HANDLE)
            m_df->vkDestroyShaderModule(dev, vertMod, nullptr);
        if (fragMod != VK_NULL_HANDLE)
            m_df->vkDestroyShaderModule(dev, fragMod, nullptr);
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertMod;
    stages[0].pName = "main";

    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragMod;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo inputAsm{};
    inputAsm.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAsm.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
    raster.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo msaa{};
    msaa.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    msaa.rasterizationSamples = m_window->sampleCountFlagBits();

    VkPipelineColorBlendAttachmentState blendAtt{};
    blendAtt.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &blendAtt;

    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynInfo{};
    dynInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynInfo.dynamicStateCount = 2;
    dynInfo.pDynamicStates = dynStates;

    VkPipelineDepthStencilStateCreateInfo dsInfo{};
    dsInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dsInfo.depthTestEnable = VK_FALSE;
    dsInfo.depthWriteEnable = VK_FALSE;
    dsInfo.stencilTestEnable = VK_FALSE;

    VkPipelineCacheCreateInfo cacheInfo{};
    cacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    m_df->vkCreatePipelineCache(dev, &cacheInfo, nullptr, &m_pipelineCache);

    VkGraphicsPipelineCreateInfo pipeInfo{};
    pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeInfo.stageCount = 2;
    pipeInfo.pStages = stages;
    pipeInfo.pVertexInputState = &vertexInput;
    pipeInfo.pInputAssemblyState = &inputAsm;
    pipeInfo.pViewportState = &viewportState;
    pipeInfo.pRasterizationState = &raster;
    pipeInfo.pMultisampleState = &msaa;
    pipeInfo.pDepthStencilState = &dsInfo;
    pipeInfo.pColorBlendState = &blend;
    pipeInfo.pDynamicState = &dynInfo;
    pipeInfo.layout = m_pipelineLayout;
    pipeInfo.renderPass = m_window->defaultRenderPass();

    VkResult res = m_df->vkCreateGraphicsPipelines(dev, m_pipelineCache, 1, &pipeInfo, nullptr, &m_pipeline);
    if (res != VK_SUCCESS)
        ADM_warning("[Vulkan] vkCreateGraphicsPipelines failed (%d)\n", (int)res);

    m_df->vkDestroyShaderModule(dev, vertMod, nullptr);
    m_df->vkDestroyShaderModule(dev, fragMod, nullptr);

    return res == VK_SUCCESS;
}

void AdmVulkanRenderer::transitionImage(VkCommandBuffer cb, VkImage image, VkImageLayout oldLayout,
                                        VkImageLayout newLayout, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                                        VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage)
{
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;

    m_df->vkCmdPipelineBarrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

void AdmVulkanRenderer::initResources()
{
    VkDevice dev = m_window->device();
    m_df = m_window->vulkanInstance()->deviceFunctions(dev);
    if (!m_df)
    {
        ADM_warning("[Vulkan] Failed to get device functions\n");
        return;
    }

    VkSamplerCreateInfo sampInfo{};
    sampInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampInfo.magFilter = VK_FILTER_LINEAR;
    sampInfo.minFilter = VK_FILTER_LINEAR;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

    if (m_df->vkCreateSampler(dev, &sampInfo, nullptr, &m_sampler) != VK_SUCCESS)
    {
        ADM_warning("[Vulkan] Failed to create sampler\n");
        return;
    }

    const uint32_t uvW = m_width / 2;
    const uint32_t uvH = m_height / 2;
    const VkDeviceSize totalBytes = (VkDeviceSize)m_width * m_height + 2 * (VkDeviceSize)uvW * uvH;

    if (!createPlaneTexture(m_texY, m_width, m_height) || !createPlaneTexture(m_texU, uvW, uvH) ||
        !createPlaneTexture(m_texV, uvW, uvH) || !createStagingBuffers(totalBytes) || !createDescriptors() ||
        !createPipeline())
    {
        ADM_warning("[Vulkan] Failed to initialize resources\n");
        return;
    }

    m_ready = true;
    m_texturesInitialized = false;
    ADM_info("[Vulkan] Resources initialized (%ux%u)\n", m_width, m_height);
}

void AdmVulkanRenderer::initSwapChainResources()
{
}

void AdmVulkanRenderer::releaseSwapChainResources()
{
}

void AdmVulkanRenderer::releaseResources()
{
    if (!m_df)
        return;

    VkDevice dev = m_window->device();
    m_df->vkDeviceWaitIdle(dev);

    if (m_pipeline != VK_NULL_HANDLE)
        m_df->vkDestroyPipeline(dev, m_pipeline, nullptr);
    if (m_pipelineCache != VK_NULL_HANDLE)
        m_df->vkDestroyPipelineCache(dev, m_pipelineCache, nullptr);
    if (m_pipelineLayout != VK_NULL_HANDLE)
        m_df->vkDestroyPipelineLayout(dev, m_pipelineLayout, nullptr);
    if (m_descPool != VK_NULL_HANDLE)
        m_df->vkDestroyDescriptorPool(dev, m_descPool, nullptr);
    if (m_descLayout != VK_NULL_HANDLE)
        m_df->vkDestroyDescriptorSetLayout(dev, m_descLayout, nullptr);
    if (m_sampler != VK_NULL_HANDLE)
        m_df->vkDestroySampler(dev, m_sampler, nullptr);

    m_pipeline = VK_NULL_HANDLE;
    m_pipelineCache = VK_NULL_HANDLE;
    m_pipelineLayout = VK_NULL_HANDLE;
    m_descPool = VK_NULL_HANDLE;
    m_descLayout = VK_NULL_HANDLE;
    m_descSet = VK_NULL_HANDLE;
    m_sampler = VK_NULL_HANDLE;

    destroyStagingBuffers();
    destroyPlaneTexture(m_texY);
    destroyPlaneTexture(m_texU);
    destroyPlaneTexture(m_texV);

    m_ready = false;
    m_texturesInitialized = false;
}

void AdmVulkanRenderer::startNextFrame()
{
    VkCommandBuffer cb = m_window->currentCommandBuffer();
    const QSize sz = m_window->swapChainImageSize();

    bool hasFrame = false;
    std::vector<uint8_t> frameBytes;
    bool upload = m_window->consumeFrame(frameBytes, hasFrame);

    static bool loggedFrame = false;
    if (!loggedFrame)
    {
        loggedFrame = true;
        ADM_info("[Vulkan] First startNextFrame: ready=%d, hasFrame=%d, upload=%d, swapchain=%dx%d\n", (int)m_ready,
                 (int)hasFrame, (int)upload, sz.width(), sz.height());
    }

    if (m_ready && upload && !frameBytes.empty())
    {
        const int frameIdx = m_window->currentFrame();
        StagingBuffer &sb = m_staging[frameIdx];

        void *mapped = nullptr;
        if (m_df->vkMapMemory(m_window->device(), sb.memory, 0, sb.size, 0, &mapped) == VK_SUCCESS)
        {
            std::memcpy(mapped, frameBytes.data(), frameBytes.size());
            m_df->vkUnmapMemory(m_window->device(), sb.memory);

            VkImageLayout oldLayout =
                m_texturesInitialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            VkAccessFlags srcAccess = m_texturesInitialized ? VK_ACCESS_SHADER_READ_BIT : 0;
            VkPipelineStageFlags srcStage =
                m_texturesInitialized ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

            transitionImage(cb, m_texY.image, oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, srcAccess,
                            VK_ACCESS_TRANSFER_WRITE_BIT, srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT);
            transitionImage(cb, m_texU.image, oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, srcAccess,
                            VK_ACCESS_TRANSFER_WRITE_BIT, srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT);
            transitionImage(cb, m_texV.image, oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, srcAccess,
                            VK_ACCESS_TRANSFER_WRITE_BIT, srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT);

            const VkDeviceSize ySize = (VkDeviceSize)m_texY.width * m_texY.height;
            const VkDeviceSize uvSize = (VkDeviceSize)m_texU.width * m_texU.height;

            auto copyPlane = [&](const PlaneTexture &tex, VkDeviceSize offset) {
                VkBufferImageCopy region{};
                region.bufferOffset = offset;
                region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                region.imageSubresource.layerCount = 1;
                region.imageExtent = {tex.width, tex.height, 1};
                m_df->vkCmdCopyBufferToImage(cb, sb.buffer, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                             &region);
            };

            copyPlane(m_texY, 0);
            copyPlane(m_texU, ySize);
            copyPlane(m_texV, ySize + uvSize);

            transitionImage(cb, m_texY.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            transitionImage(cb, m_texU.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            transitionImage(cb, m_texV.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

            m_texturesInitialized = true;
        }
    }

    VkClearValue clearVals[2]{};
    clearVals[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    clearVals[1].depthStencil = {1.0f, 0};

    VkRenderPassBeginInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpInfo.renderPass = m_window->defaultRenderPass();
    rpInfo.framebuffer = m_window->currentFramebuffer();
    rpInfo.renderArea.extent = {(uint32_t)sz.width(), (uint32_t)sz.height()};
    rpInfo.clearValueCount = 2;
    rpInfo.pClearValues = clearVals;

    m_df->vkCmdBeginRenderPass(cb, &rpInfo, VK_SUBPASS_CONTENTS_INLINE);

    if (m_ready && m_texturesInitialized && hasFrame)
    {
        static bool loggedDraw = false;
        if (!loggedDraw)
        {
            loggedDraw = true;
            ADM_info("[Vulkan] First draw: swapchain=%dx%d, upload=%d, bytes=%zu\n", sz.width(), sz.height(),
                     (int)upload, frameBytes.size());
        }
        VkViewport viewport{0.0f, 0.0f, (float)sz.width(), (float)sz.height(), 0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {(uint32_t)sz.width(), (uint32_t)sz.height()}};
        m_df->vkCmdSetViewport(cb, 0, 1, &viewport);
        m_df->vkCmdSetScissor(cb, 0, 1, &scissor);

        m_df->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);
        m_df->vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &m_descSet, 0,
                                      nullptr);
        m_df->vkCmdDraw(cb, 4, 1, 0, 0);
    }

    m_df->vkCmdEndRenderPass(cb);
    m_window->frameReady();
}

class VulkanContainerFilter : public QObject
{
  public:
    VulkanContainerFilter(QWidget *videoWidget, QWidget *container)
        : QObject(container), m_videoWidget(videoWidget), m_container(container)
    {
    }

  protected:
    bool eventFilter(QObject *obj, QEvent *ev) override
    {
        if (m_videoWidget && m_container &&
            (ev->type() == QEvent::Move || ev->type() == QEvent::Resize || ev->type() == QEvent::LayoutRequest ||
             ev->type() == QEvent::Show))
        {
            QWidget *top = m_videoWidget->window();
            if (top && top != m_videoWidget)
                m_container->move(m_videoWidget->mapTo(top, QPoint(0, 0)));
        }
        return QObject::eventFilter(obj, ev);
    }

  private:
    QWidget *m_videoWidget;
    QWidget *m_container;
};

/**
 * \class VulkanRender
 */
class VulkanRender : public VideoRenderBase
{
  public:
    VulkanRender();
    ~VulkanRender() override;

    bool init(GUI_WindowInfo *window, uint32_t w, uint32_t h, float zoom) override;
    bool stop() override;
    bool displayImage(ADMImage *pic) override;
    bool changeZoom(float newZoom) override;
    bool refresh() override;
    bool usingUIRedraw() override
    {
        return false;
    }
    const char *getName() override
    {
        return "Vulkan";
    }

  private:
    QVulkanInstance *m_instance = nullptr;
    AdmVulkanWindow *m_vkWindow = nullptr;
    QWidget *m_container = nullptr;
    QWidget *m_videoWidget = nullptr;
    VulkanContainerFilter *m_filter = nullptr;
    bool m_isWayland = false;
};

VulkanRender::VulkanRender()
{
    ADM_info("[Vulkan] Creating renderer\n");
}

VulkanRender::~VulkanRender()
{
    stop();
}

bool VulkanRender::init(GUI_WindowInfo *window, uint32_t w, uint32_t h, float zoom)
{
    ADM_info("[Vulkan] Initializing renderer (%ux%u, zoom=%.2f)\n", w, h, zoom);
    baseInit(w, h, zoom);

    m_instance = new QVulkanInstance();
    m_instance->setApiVersion(QVersionNumber(1, 0));

#ifdef __APPLE__
    QByteArrayList exts;
    for (const auto &ext : m_instance->supportedExtensions())
    {
        if (ext.name == "VK_KHR_portability_enumeration")
            exts << ext.name;
    }
    if (!exts.isEmpty())
        m_instance->setExtensions(exts);
#endif

    if (!m_instance->create())
    {
        ADM_warning("[Vulkan] QVulkanInstance::create() failed (error %d)\n", (int)m_instance->errorCode());
        delete m_instance;
        m_instance = nullptr;
        return false;
    }

    m_vkWindow = new AdmVulkanWindow(w, h);
    m_vkWindow->setVulkanInstance(m_instance);

    m_videoWidget = static_cast<QWidget *>(window->widget);
    m_isWayland = (admDetectQtEngine() == QT_WAYLAND_ENGINE);

    QWidget *containerParent = m_videoWidget;
    QPoint containerPos(0, 0);
    if (m_isWayland && m_videoWidget && m_videoWidget->window() && m_videoWidget->window() != m_videoWidget)
    {
        containerParent = m_videoWidget->window();
        containerPos = m_videoWidget->mapTo(containerParent, QPoint(0, 0));
    }

    m_container = QWidget::createWindowContainer(m_vkWindow, containerParent);
    if (!m_container)
    {
        ADM_warning("[Vulkan] QWidget::createWindowContainer() failed\n");
        stop();
        return false;
    }

    if (m_isWayland && containerParent != m_videoWidget)
    {
        m_filter = new VulkanContainerFilter(m_videoWidget, m_container);
        m_videoWidget->installEventFilter(m_filter);
        containerParent->installEventFilter(m_filter);
    }

    m_container->move(containerPos);
    m_container->resize(displayWidth, displayHeight);
    m_container->show();
    m_container->raise();

    ADM_info("[Vulkan] Renderer initialized (container=%p, pos=%d,%d, %ux%u, wayland=%d)\n", m_container,
             containerPos.x(), containerPos.y(), displayWidth, displayHeight, (int)m_isWayland);
    return true;
}

bool VulkanRender::stop()
{
    if (m_filter)
    {
        if (m_videoWidget)
            m_videoWidget->removeEventFilter(m_filter);
        if (m_videoWidget && m_videoWidget->window())
            m_videoWidget->window()->removeEventFilter(m_filter);
        m_filter = nullptr; // owned by m_container
    }
    m_videoWidget = nullptr;

    if (m_container)
    {
        ADM_info("[Vulkan] Stopping renderer\n");
        m_container->setParent(nullptr);
        delete m_container; // also destroys m_vkWindow
        m_container = nullptr;
        m_vkWindow = nullptr;
    }
    else if (m_vkWindow)
    {
        delete m_vkWindow;
        m_vkWindow = nullptr;
    }

    if (m_instance)
    {
        delete m_instance;
        m_instance = nullptr;
    }
    return true;
}

bool VulkanRender::displayImage(ADMImage *pic)
{
    if (!m_vkWindow)
        return false;
    m_vkWindow->updateFrame(pic);
    return true;
}

bool VulkanRender::changeZoom(float newZoom)
{
    calcDisplayFromZoom(newZoom);
    currentZoom = newZoom;
    if (m_container)
        m_container->resize(displayWidth, displayHeight);
    if (m_vkWindow)
        m_vkWindow->requestUpdate();
    return true;
}

bool VulkanRender::refresh()
{
    if (m_vkWindow)
        m_vkWindow->requestUpdate();
    return true;
}

} // namespace

VideoRenderBase *spawnVulkanRender(void)
{
    return new VulkanRender();
}
