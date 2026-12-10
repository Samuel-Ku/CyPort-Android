// Shadow-only MetalFX capture. This allocation and its Vulkan context live until process exit.
namespace npu_shadow {

constexpr VkDeviceSize kBytes = VkDeviceSize{npu::kShadowWidth} * npu::kShadowHeight * 4;
vk::VkAllocatedBuffer g_readback;
std::atomic<bool> g_enabled{false};
// Held from capture recording through the worker's last read. On a failed submit/wait
// leave it held permanently: the GPU may still own it, and there is no recovery path.
std::atomic<bool> g_held{false};

void release(int) { g_held.store(false, std::memory_order_release); }

void complete() {
    if (!npu::submit_shadow(g_readback.mapped, release, 0)) release(0);
}

// SGSR 2 calls this after bringing color to its sampled home layout.
void record(CypMTLCommandBuffer* cb, const CypMTLTexture* color, uint32_t width, uint32_t height) {
    if (!g_enabled.load(std::memory_order_acquire) || !npu::shadow_ready() || cb->shadow_record_error ||
        g_held.load(std::memory_order_relaxed)) return;
    const auto& image = color->vk_img;
    if (width != npu::kShadowWidth || height != npu::kShadowHeight ||
        image.format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 || image.image == VK_NULL_HANDLE ||
        color->is_swapchain_image || !(color->vk_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        color->texture_type != 2 /* MTLTextureType2D */ || color->sample_count != 1 ||
        color->view_levels || color->view_layers || color->view_base_mip || color->view_base_layer ||
        image.depth != 1 || image.mip_levels != 1 || image.array_layers != 1 ||
        color->width < npu::kShadowWidth || color->height < npu::kShadowHeight ||
        image.width < npu::kShadowWidth || image.height < npu::kShadowHeight) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            CYP_LOGI("NPU_SHADOW", "skipping incompatible MetalFX input: active %ux%u, image %ux%u, format=%d usage=0x%x",
                     width, height, image.width, image.height, static_cast<int>(image.format), color->vk_usage);
        }
        return;
    }
    bool free = false;
    if (!g_held.compare_exchange_strong(free, true, std::memory_order_acquire, std::memory_order_relaxed)) return;
    cb->shadow_capture = true;

    const auto home = tex_home_layout(color);
    VkImageMemoryBarrier layout{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    layout.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    layout.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    layout.oldLayout = home;
    layout.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    layout.srcQueueFamilyIndex = layout.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    layout.image = image.image;
    layout.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &layout);

    // Zero row length / image height means tightly packed rows, even if the texture is larger.
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {npu::kShadowWidth, npu::kShadowHeight, 1};
    vkCmdCopyImageToBuffer(cb->cmd, image.image, layout.newLayout, g_readback.buffer, 1, &region);

    layout.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    layout.newLayout = home;
    layout.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    layout.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = g_readback.buffer;
    host.size = kBytes;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, nullptr, 1, &host, 1, &layout);
    // End in the original layout; no change to Metal's tracking, output, or temporal history.
}

}  // namespace npu_shadow
