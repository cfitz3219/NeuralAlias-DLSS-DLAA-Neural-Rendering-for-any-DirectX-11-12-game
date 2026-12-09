// The Vulkan calls the glass menu makes, as the next layer's (or the driver's) functions: a
// layer must never call back into the loader, and must hand its own command buffers to the
// loader's "set device loader data" callback before use.
#pragma once

#include <vulkan/vulkan.h>

// windows.h makes CreateSemaphore a macro (CreateSemaphoreW); here it is Vulkan's function name.
#ifdef CreateSemaphore
#undef CreateSemaphore
#endif

namespace na::vkmenu {

#define NA_VKMENU_FNS(X)                                                                                                         \
    X(CreateImage) X(DestroyImage) X(CreateImageView) X(DestroyImageView) X(CreateBuffer) X(DestroyBuffer) X(AllocateMemory)     \
    X(FreeMemory) X(MapMemory) X(UnmapMemory) X(BindBufferMemory) X(BindImageMemory) X(GetImageMemoryRequirements)               \
    X(GetBufferMemoryRequirements) X(FlushMappedMemoryRanges) X(InvalidateMappedMemoryRanges) X(CreateSampler) X(DestroySampler) \
    X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateGraphicsPipelines)               \
    X(DestroyPipeline) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateDescriptorSetLayout)                             \
    X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets)                     \
    X(FreeDescriptorSets) X(UpdateDescriptorSets) X(CreateShaderModule) X(DestroyShaderModule) X(CreateCommandPool)              \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer)              \
    X(ResetCommandBuffer) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindDescriptorSets)                  \
    X(CmdPushConstants) X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw) X(CmdDrawIndexed) X(CmdBindVertexBuffers)                  \
    X(CmdBindIndexBuffer) X(CmdPipelineBarrier) X(CmdCopyImage) X(CmdCopyImageToBuffer) X(CmdCopyBufferToImage) X(QueueSubmit)   \
    X(CreateFence) X(DestroyFence) X(GetFenceStatus) X(WaitForFences) X(ResetFences) X(CreateSemaphore) X(DestroySemaphore)      \
    X(GetSwapchainImagesKHR) X(DeviceWaitIdle)

struct Api {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    // Marks a command buffer the layer allocated as belonging to the device (the loader's callback).
    VkResult (VKAPI_PTR* set_loader_data)(VkDevice device, void* object) = nullptr;
#define NA_VKMENU_DECL(n) PFN_vk##n n = nullptr;
    NA_VKMENU_FNS(NA_VKMENU_DECL)
#undef NA_VKMENU_DECL

    bool Complete() const
    {
#define NA_VKMENU_CHECK(n) if (!n) return false;
        NA_VKMENU_FNS(NA_VKMENU_CHECK)
#undef NA_VKMENU_CHECK
        return device != VK_NULL_HANDLE;
    }
    template <class Get> void Load(VkDevice dev, Get get)
    {
        device = dev;
#define NA_VKMENU_LOAD(n) n = reinterpret_cast<PFN_vk##n>(get("vk" #n));
        NA_VKMENU_FNS(NA_VKMENU_LOAD)
#undef NA_VKMENU_LOAD
    }
    uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags want) const
    {
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & want) == want) return i;
        return ~0u;
    }
};

} // namespace na::vkmenu
