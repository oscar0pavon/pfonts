#include "vulkan.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "truetype.h"

#include "vulkan_frag_spv.h"
#include "vulkan_vert_spv.h"

#ifndef PFONTS_VULKAN_MAX_VERTICES
#define PFONTS_VULKAN_MAX_VERTICES 65536
#endif

#ifndef PFONTS_VULKAN_MAX_FONTS
#define PFONTS_VULKAN_MAX_FONTS 4
#endif

typedef struct PFontsVulkanVertex {
  float x, y;
  float u, v;
  float r, g, b, a;
} PFontsVulkanVertex;

/* The image of one font's atlas, and the set that samples it. */
typedef struct PFontsVulkanAtlas {
  const PFontsAtlas* owner;
  VkImage image;
  VkDeviceMemory memory;
  VkImageView view;
  int width;
  int height;
  VkDescriptorSet set;
} PFontsVulkanAtlas;

typedef struct PFontsVulkanFrame {
  VkBuffer buffer;
  VkDeviceMemory memory;
  PFontsVulkanVertex* mapped;
} PFontsVulkanFrame;

static PFontsVulkanContext pfonts_vk_context;
static int pfonts_vk_ready = 0;

static VkDescriptorSetLayout pfonts_vk_descriptor_set_layout;
static VkPipelineLayout pfonts_vk_pipeline_layout;
static VkPipeline pfonts_vk_pipeline;
static VkSampler pfonts_vk_sampler;
static VkDescriptorPool pfonts_vk_descriptor_pool;

/* One for each font that has been synced. An image is recreated whenever its
 * atlas grows; see pfonts_vulkan_sync_atlas(). */
static PFontsVulkanAtlas pfonts_vk_atlases[PFONTS_VULKAN_MAX_FONTS];

static PFontsVulkanFrame* pfonts_vk_frames; /* pfonts_vk_context.frame_count of them */

static VkCommandBuffer pfonts_vk_current_cmd;
static uint32_t pfonts_vk_current_frame;
static uint32_t pfonts_vk_vertex_count;
/* The vertices from here on are not drawn yet and sample this atlas. */
static uint32_t pfonts_vk_run_start;
static const PFontsAtlas* pfonts_vk_run_atlas;
static int pfonts_vk_is_batching;
static int pfonts_vk_overflow_warned;

static float pfonts_vk_screen_width = 1.f;
static float pfonts_vk_screen_height = 1.f;

static uint32_t pfonts_vk_find_memory_type(uint32_t type_filter,
                                           VkMemoryPropertyFlags properties) {
  VkPhysicalDeviceMemoryProperties memory_properties;
  vkGetPhysicalDeviceMemoryProperties(pfonts_vk_context.physical_device,
                                      &memory_properties);

  for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++) {
    if ((type_filter & (1u << i)) &&
        (memory_properties.memoryTypes[i].propertyFlags & properties) ==
            properties)
      return i;
  }

  printf("pfonts_vulkan: no suitable memory type\n");
  return 0;
}

static int pfonts_vk_create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                   VkMemoryPropertyFlags properties,
                                   VkBuffer* out_buffer,
                                   VkDeviceMemory* out_memory) {
  VkBufferCreateInfo buffer_info = {0};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.size = size;
  buffer_info.usage = usage;
  buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

  if (vkCreateBuffer(pfonts_vk_context.device, &buffer_info, NULL,
                     out_buffer) != VK_SUCCESS) {
    printf("pfonts_vulkan: can't create buffer\n");
    return 0;
  }

  VkMemoryRequirements requirements;
  vkGetBufferMemoryRequirements(pfonts_vk_context.device, *out_buffer,
                                &requirements);

  VkMemoryAllocateInfo alloc_info = {0};
  alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc_info.allocationSize = requirements.size;
  alloc_info.memoryTypeIndex =
      pfonts_vk_find_memory_type(requirements.memoryTypeBits, properties);

  if (vkAllocateMemory(pfonts_vk_context.device, &alloc_info, NULL,
                       out_memory) != VK_SUCCESS) {
    printf("pfonts_vulkan: can't allocate buffer memory\n");
    vkDestroyBuffer(pfonts_vk_context.device, *out_buffer, NULL);
    *out_buffer = VK_NULL_HANDLE;
    return 0;
  }

  vkBindBufferMemory(pfonts_vk_context.device, *out_buffer, *out_memory, 0);

  return 1;
}

/* Atlas uploads are transfer commands, which Vulkan does not allow inside an
 * active render pass instance - unlike glTexSubImage2D, which opengl.c can
 * call any time, including mid glBegin/glEnd. This one-shot buffer plus a
 * wait is the simplest correct way to do that outside one; it is not meant
 * to run every frame; pfonts_vulkan_sync_atlas() only calls it when the atlas
 * actually changed. */
static VkCommandBuffer pfonts_vk_begin_one_shot() {
  VkCommandBufferAllocateInfo alloc_info = {0};
  alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  alloc_info.commandPool = pfonts_vk_context.command_pool;
  alloc_info.commandBufferCount = 1;

  VkCommandBuffer cmd;
  vkAllocateCommandBuffers(pfonts_vk_context.device, &alloc_info, &cmd);

  VkCommandBufferBeginInfo begin_info = {0};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

  vkBeginCommandBuffer(cmd, &begin_info);

  return cmd;
}

static void pfonts_vk_end_one_shot(VkCommandBuffer cmd) {
  vkEndCommandBuffer(cmd);

  VkSubmitInfo submit_info = {0};
  submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit_info.commandBufferCount = 1;
  submit_info.pCommandBuffers = &cmd;

  vkQueueSubmit(pfonts_vk_context.queue, 1, &submit_info, VK_NULL_HANDLE);
  vkQueueWaitIdle(pfonts_vk_context.queue);

  vkFreeCommandBuffers(pfonts_vk_context.device, pfonts_vk_context.command_pool,
                       1, &cmd);
}

static void pfonts_vk_destroy_atlas_image(PFontsVulkanAtlas* atlas) {
  if (atlas->view) {
    vkDestroyImageView(pfonts_vk_context.device, atlas->view, NULL);
    atlas->view = VK_NULL_HANDLE;
  }

  if (atlas->image) {
    vkDestroyImage(pfonts_vk_context.device, atlas->image, NULL);
    atlas->image = VK_NULL_HANDLE;
  }

  if (atlas->memory) {
    vkFreeMemory(pfonts_vk_context.device, atlas->memory, NULL);
    atlas->memory = VK_NULL_HANDLE;
  }
}

static int pfonts_vk_create_atlas_image(PFontsVulkanAtlas* atlas, int width,
                                        int height) {
  pfonts_vk_destroy_atlas_image(atlas);

  VkImageCreateInfo image_info = {0};
  image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.extent.width = (uint32_t)width;
  image_info.extent.height = (uint32_t)height;
  image_info.extent.depth = 1;
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.format = VK_FORMAT_R8_UNORM;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;

  if (vkCreateImage(pfonts_vk_context.device, &image_info, NULL,
                    &atlas->image) != VK_SUCCESS) {
    printf("pfonts_vulkan: can't create atlas image\n");
    return 0;
  }

  VkMemoryRequirements requirements;
  vkGetImageMemoryRequirements(pfonts_vk_context.device, atlas->image,
                               &requirements);

  VkMemoryAllocateInfo alloc_info = {0};
  alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc_info.allocationSize = requirements.size;
  alloc_info.memoryTypeIndex = pfonts_vk_find_memory_type(
      requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

  if (vkAllocateMemory(pfonts_vk_context.device, &alloc_info, NULL,
                       &atlas->memory) != VK_SUCCESS) {
    printf("pfonts_vulkan: can't allocate atlas image memory\n");
    vkDestroyImage(pfonts_vk_context.device, atlas->image, NULL);
    atlas->image = VK_NULL_HANDLE;
    return 0;
  }

  vkBindImageMemory(pfonts_vk_context.device, atlas->image,
                    atlas->memory, 0);

  VkImageViewCreateInfo view_info = {0};
  view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_info.image = atlas->image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = VK_FORMAT_R8_UNORM;
  view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  view_info.subresourceRange.levelCount = 1;
  view_info.subresourceRange.layerCount = 1;

  if (vkCreateImageView(pfonts_vk_context.device, &view_info, NULL,
                        &atlas->view) != VK_SUCCESS) {
    printf("pfonts_vulkan: can't create atlas image view\n");
    return 0;
  }

  atlas->width = width;
  atlas->height = height;

  return 1;
}

static void pfonts_vk_transition_atlas(VkCommandBuffer cmd, VkImage image,
                                       VkImageLayout old_layout,
                                       VkImageLayout new_layout,
                                       VkAccessFlags src_access,
                                       VkAccessFlags dst_access,
                                       VkPipelineStageFlags src_stage,
                                       VkPipelineStageFlags dst_stage) {
  VkImageMemoryBarrier barrier = {0};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.oldLayout = old_layout;
  barrier.newLayout = new_layout;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  barrier.subresourceRange.levelCount = 1;
  barrier.subresourceRange.layerCount = 1;
  barrier.srcAccessMask = src_access;
  barrier.dstAccessMask = dst_access;

  vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1,
                       &barrier);
}

static void pfonts_vk_update_descriptor_set(const PFontsVulkanAtlas* atlas) {
  VkDescriptorImageInfo image_info = {0};
  image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  image_info.imageView = atlas->view;
  image_info.sampler = pfonts_vk_sampler;

  VkWriteDescriptorSet write = {0};
  write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  write.dstSet = atlas->set;
  write.dstBinding = 0;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  write.pImageInfo = &image_info;

  vkUpdateDescriptorSets(pfonts_vk_context.device, 1, &write, 0, NULL);
}

/* The slot of an atlas, or with a NULL one a free slot. */
static PFontsVulkanAtlas* pfonts_vk_find_atlas(const PFontsAtlas* owner) {
  for (int i = 0; i < PFONTS_VULKAN_MAX_FONTS; i++)
    if (pfonts_vk_atlases[i].owner == owner)
      return &pfonts_vk_atlases[i];

  return NULL;
}

void pfonts_vulkan_sync_atlas() {
  if (!pfonts_vk_ready || !pfonts_atlas->data)
    return;

  PFontsVulkanAtlas* atlas = pfonts_vk_find_atlas(pfonts_atlas);

  if (!atlas)
    atlas = pfonts_vk_find_atlas(NULL);

  if (!atlas) {
    printf("pfonts_vulkan: more than %d fonts\n", PFONTS_VULKAN_MAX_FONTS);
    return;
  }

  atlas->owner = pfonts_atlas;

  int need_new_image = !atlas->image ||
                       atlas->width != pfonts_atlas->width ||
                       atlas->height != pfonts_atlas->height;

  if (!need_new_image && !pfonts_atlas->is_dirty)
    return;

  VkDeviceSize image_size =
      (VkDeviceSize)pfonts_atlas->width * (VkDeviceSize)pfonts_atlas->height;

  VkBuffer staging_buffer;
  VkDeviceMemory staging_memory;

  if (!pfonts_vk_create_buffer(
          image_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
          &staging_buffer, &staging_memory))
    return;

  void* mapped;
  vkMapMemory(pfonts_vk_context.device, staging_memory, 0, image_size, 0,
             &mapped);
  memcpy(mapped, pfonts_atlas->data, (size_t)image_size);
  vkUnmapMemory(pfonts_vk_context.device, staging_memory);

  if (need_new_image) {
    if (!pfonts_vk_create_atlas_image(atlas, pfonts_atlas->width,
                                      pfonts_atlas->height)) {
      vkDestroyBuffer(pfonts_vk_context.device, staging_buffer, NULL);
      vkFreeMemory(pfonts_vk_context.device, staging_memory, NULL);
      return;
    }
  }

  VkCommandBuffer cmd = pfonts_vk_begin_one_shot();

  pfonts_vk_transition_atlas(
      cmd, atlas->image,
      need_new_image ? VK_IMAGE_LAYOUT_UNDEFINED
                     : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      need_new_image ? 0 : VK_ACCESS_SHADER_READ_BIT,
      VK_ACCESS_TRANSFER_WRITE_BIT,
      need_new_image ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                     : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT);

  VkBufferImageCopy region = {0};
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.layerCount = 1;
  region.imageExtent.width = (uint32_t)pfonts_atlas->width;
  region.imageExtent.height = (uint32_t)pfonts_atlas->height;
  region.imageExtent.depth = 1;

  vkCmdCopyBufferToImage(cmd, staging_buffer, atlas->image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

  pfonts_vk_transition_atlas(cmd, atlas->image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

  pfonts_vk_end_one_shot(cmd);

  vkDestroyBuffer(pfonts_vk_context.device, staging_buffer, NULL);
  vkFreeMemory(pfonts_vk_context.device, staging_memory, NULL);

  if (need_new_image)
    pfonts_vk_update_descriptor_set(atlas);

  pfonts_atlas->is_dirty = 0;
}

static int pfonts_vk_create_descriptor_set_layout() {
  VkDescriptorSetLayoutBinding binding = {0};
  binding.binding = 0;
  binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  binding.descriptorCount = 1;
  binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

  VkDescriptorSetLayoutCreateInfo layout_info = {0};
  layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  layout_info.bindingCount = 1;
  layout_info.pBindings = &binding;

  return vkCreateDescriptorSetLayout(pfonts_vk_context.device, &layout_info,
                                     NULL,
                                     &pfonts_vk_descriptor_set_layout) ==
         VK_SUCCESS;
}

static int pfonts_vk_create_descriptor_pool_and_set() {
  VkDescriptorPoolSize pool_size = {0};
  pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  pool_size.descriptorCount = PFONTS_VULKAN_MAX_FONTS;

  VkDescriptorPoolCreateInfo pool_info = {0};
  pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;
  pool_info.maxSets = PFONTS_VULKAN_MAX_FONTS;

  if (vkCreateDescriptorPool(pfonts_vk_context.device, &pool_info, NULL,
                            &pfonts_vk_descriptor_pool) != VK_SUCCESS)
    return 0;

  VkDescriptorSetAllocateInfo alloc_info = {0};
  alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  alloc_info.descriptorPool = pfonts_vk_descriptor_pool;
  alloc_info.descriptorSetCount = 1;
  alloc_info.pSetLayouts = &pfonts_vk_descriptor_set_layout;

  for (int i = 0; i < PFONTS_VULKAN_MAX_FONTS; i++)
    if (vkAllocateDescriptorSets(pfonts_vk_context.device, &alloc_info,
                                 &pfonts_vk_atlases[i].set) != VK_SUCCESS)
      return 0;

  return 1;
}

static int pfonts_vk_create_sampler() {
  VkSamplerCreateInfo sampler_info = {0};
  sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  sampler_info.magFilter = VK_FILTER_LINEAR;
  sampler_info.minFilter = VK_FILTER_LINEAR;
  sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.maxLod = 1.f;

  return vkCreateSampler(pfonts_vk_context.device, &sampler_info, NULL,
                         &pfonts_vk_sampler) == VK_SUCCESS;
}

static VkShaderModule pfonts_vk_create_shader_module(const unsigned char* code,
                                                     unsigned int size) {
  VkShaderModuleCreateInfo create_info = {0};
  create_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  create_info.codeSize = size;
  create_info.pCode = (const uint32_t*)code;

  VkShaderModule module;

  if (vkCreateShaderModule(pfonts_vk_context.device, &create_info, NULL,
                           &module) != VK_SUCCESS)
    return VK_NULL_HANDLE;

  return module;
}

static int pfonts_vk_create_pipeline() {
  VkShaderModule vertex_module =
      pfonts_vk_create_shader_module(vulkan_vert_spv, vulkan_vert_spv_len);
  VkShaderModule fragment_module =
      pfonts_vk_create_shader_module(vulkan_frag_spv, vulkan_frag_spv_len);

  if (!vertex_module || !fragment_module) {
    printf("pfonts_vulkan: can't create shader modules\n");
    return 0;
  }

  VkPipelineShaderStageCreateInfo stages[2] = {0};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vertex_module;
  stages[0].pName = "main";
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = fragment_module;
  stages[1].pName = "main";

  VkVertexInputBindingDescription binding = {0};
  binding.binding = 0;
  binding.stride = sizeof(PFontsVulkanVertex);
  binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

  VkVertexInputAttributeDescription attributes[3] = {0};
  attributes[0].location = 0;
  attributes[0].format = VK_FORMAT_R32G32_SFLOAT;
  attributes[0].offset = offsetof(PFontsVulkanVertex, x);
  attributes[1].location = 1;
  attributes[1].format = VK_FORMAT_R32G32_SFLOAT;
  attributes[1].offset = offsetof(PFontsVulkanVertex, u);
  attributes[2].location = 2;
  attributes[2].format = VK_FORMAT_R32G32B32A32_SFLOAT;
  attributes[2].offset = offsetof(PFontsVulkanVertex, r);

  VkPipelineVertexInputStateCreateInfo vertex_input = {0};
  vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
  vertex_input.vertexBindingDescriptionCount = 1;
  vertex_input.pVertexBindingDescriptions = &binding;
  vertex_input.vertexAttributeDescriptionCount = 3;
  vertex_input.pVertexAttributeDescriptions = attributes;

  VkPipelineInputAssemblyStateCreateInfo input_assembly = {0};
  input_assembly.sType =
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

  VkPipelineViewportStateCreateInfo viewport_state = {0};
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.viewportCount = 1;
  viewport_state.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo rasterizer = {0};
  rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
  rasterizer.cullMode = VK_CULL_MODE_NONE;
  rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rasterizer.lineWidth = 1.f;

  VkPipelineMultisampleStateCreateInfo multisample = {0};
  multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  multisample.rasterizationSamples = pfonts_vk_context.sample_count
                                         ? pfonts_vk_context.sample_count
                                         : VK_SAMPLE_COUNT_1_BIT;

  /* No depth test: text is drawn as a 2D overlay, after everything else. */
  VkPipelineDepthStencilStateCreateInfo depth_stencil = {0};
  depth_stencil.sType =
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  depth_stencil.depthTestEnable = VK_FALSE;
  depth_stencil.depthWriteEnable = VK_FALSE;

  VkPipelineColorBlendAttachmentState blend_attachment = {0};
  blend_attachment.blendEnable = VK_TRUE;
  blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
  blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  blend_attachment.colorBlendOp = VK_BLEND_OP_ADD;
  blend_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
  blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  blend_attachment.alphaBlendOp = VK_BLEND_OP_ADD;
  blend_attachment.colorWriteMask =
      VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

  VkPipelineColorBlendStateCreateInfo color_blend = {0};
  color_blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  color_blend.attachmentCount = 1;
  color_blend.pAttachments = &blend_attachment;

  VkDynamicState dynamic_states[2] = {VK_DYNAMIC_STATE_VIEWPORT,
                                      VK_DYNAMIC_STATE_SCISSOR};

  VkPipelineDynamicStateCreateInfo dynamic_state = {0};
  dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic_state.dynamicStateCount = 2;
  dynamic_state.pDynamicStates = dynamic_states;

  VkPushConstantRange push_constant = {0};
  push_constant.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
  push_constant.size = sizeof(float) * 2; /* screen_size, see vulkan_vert.vert */

  VkPipelineLayoutCreateInfo layout_info = {0};
  layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  layout_info.setLayoutCount = 1;
  layout_info.pSetLayouts = &pfonts_vk_descriptor_set_layout;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &push_constant;

  int ok = vkCreatePipelineLayout(pfonts_vk_context.device, &layout_info, NULL,
                                  &pfonts_vk_pipeline_layout) == VK_SUCCESS;

  if (ok) {
    VkGraphicsPipelineCreateInfo pipeline_info = {0};
    pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &vertex_input;
    pipeline_info.pInputAssemblyState = &input_assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &rasterizer;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pDepthStencilState = &depth_stencil;
    pipeline_info.pColorBlendState = &color_blend;
    pipeline_info.pDynamicState = &dynamic_state;
    pipeline_info.layout = pfonts_vk_pipeline_layout;
    pipeline_info.renderPass = pfonts_vk_context.render_pass;
    pipeline_info.subpass = 0;

    ok = vkCreateGraphicsPipelines(pfonts_vk_context.device, VK_NULL_HANDLE, 1,
                                   &pipeline_info, NULL,
                                   &pfonts_vk_pipeline) == VK_SUCCESS;
  }

  vkDestroyShaderModule(pfonts_vk_context.device, vertex_module, NULL);
  vkDestroyShaderModule(pfonts_vk_context.device, fragment_module, NULL);

  if (!ok)
    printf("pfonts_vulkan: can't create pipeline\n");

  return ok;
}

static int pfonts_vk_create_frames() {
  pfonts_vk_frames = (PFontsVulkanFrame*)calloc(pfonts_vk_context.frame_count,
                                                sizeof(PFontsVulkanFrame));

  if (!pfonts_vk_frames) {
    printf("pfonts_vulkan: can't allocate frame array\n");
    return 0;
  }

  VkDeviceSize size = sizeof(PFontsVulkanVertex) * PFONTS_VULKAN_MAX_VERTICES;

  for (uint32_t i = 0; i < pfonts_vk_context.frame_count; i++) {
    if (!pfonts_vk_create_buffer(
            size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &pfonts_vk_frames[i].buffer, &pfonts_vk_frames[i].memory))
      return 0;

    vkMapMemory(pfonts_vk_context.device, pfonts_vk_frames[i].memory, 0, size,
               0, (void**)&pfonts_vk_frames[i].mapped);
  }

  return 1;
}

int pfonts_vulkan_init(PFontsVulkanContext context) {
  if (context.frame_count == 0) {
    printf("pfonts_vulkan: frame_count must be at least 1\n");
    return 0;
  }

  pfonts_vk_context = context;

  if (!pfonts_vk_create_descriptor_set_layout())
    return 0;

  if (!pfonts_vk_create_sampler())
    return 0;

  if (!pfonts_vk_create_descriptor_pool_and_set())
    return 0;

  if (!pfonts_vk_create_pipeline())
    return 0;

  if (!pfonts_vk_create_frames())
    return 0;

  pfonts_vk_ready = 1;

  return 1;
}

void pfonts_vulkan_shutdown() {
  if (!pfonts_vk_ready)
    return;

  vkDeviceWaitIdle(pfonts_vk_context.device);

  for (uint32_t i = 0; i < pfonts_vk_context.frame_count; i++) {
    vkUnmapMemory(pfonts_vk_context.device, pfonts_vk_frames[i].memory);
    vkDestroyBuffer(pfonts_vk_context.device, pfonts_vk_frames[i].buffer, NULL);
    vkFreeMemory(pfonts_vk_context.device, pfonts_vk_frames[i].memory, NULL);
  }

  free(pfonts_vk_frames);
  pfonts_vk_frames = NULL;

  for (int i = 0; i < PFONTS_VULKAN_MAX_FONTS; i++) {
    pfonts_vk_destroy_atlas_image(&pfonts_vk_atlases[i]);
    pfonts_vk_atlases[i].owner = NULL;
  }

  vkDestroyPipeline(pfonts_vk_context.device, pfonts_vk_pipeline, NULL);
  vkDestroyPipelineLayout(pfonts_vk_context.device, pfonts_vk_pipeline_layout,
                          NULL);
  vkDestroyDescriptorPool(pfonts_vk_context.device, pfonts_vk_descriptor_pool,
                          NULL);
  vkDestroyDescriptorSetLayout(pfonts_vk_context.device,
                               pfonts_vk_descriptor_set_layout, NULL);
  vkDestroySampler(pfonts_vk_context.device, pfonts_vk_sampler, NULL);

  pfonts_vk_ready = 0;
}

void pfonts_vulkan_set_extent(float width, float height) {
  pfonts_vk_screen_width = width;
  pfonts_vk_screen_height = height;
}

void pfonts_vulkan_begin_text(VkCommandBuffer cmd, uint32_t frame_index) {
  if (!pfonts_vk_ready)
    return;

  pfonts_vk_current_cmd = cmd;
  pfonts_vk_current_frame = frame_index;
  pfonts_vk_vertex_count = 0;
  pfonts_vk_run_start = 0;
  pfonts_vk_run_atlas = NULL;
  pfonts_vk_overflow_warned = 0;
  pfonts_vk_is_batching = 1;
}

static void pfonts_vk_draw_run() {
  uint32_t count = pfonts_vk_vertex_count - pfonts_vk_run_start;
  const PFontsVulkanAtlas* atlas =
      count ? pfonts_vk_find_atlas(pfonts_vk_run_atlas) : NULL;
  uint32_t first = pfonts_vk_run_start;
  pfonts_vk_run_start = pfonts_vk_vertex_count;

  /* a font that was never synced has nothing to sample */
  if (!atlas || !atlas->image)
    return;

  VkCommandBuffer cmd = pfonts_vk_current_cmd;

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pfonts_vk_pipeline);

  VkViewport viewport = {0};
  viewport.width = pfonts_vk_screen_width;
  viewport.height = pfonts_vk_screen_height;
  viewport.minDepth = 0.f;
  viewport.maxDepth = 1.f;
  vkCmdSetViewport(cmd, 0, 1, &viewport);

  VkRect2D scissor = {0};
  scissor.extent.width = (uint32_t)pfonts_vk_screen_width;
  scissor.extent.height = (uint32_t)pfonts_vk_screen_height;
  vkCmdSetScissor(cmd, 0, 1, &scissor);

  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          pfonts_vk_pipeline_layout, 0, 1, &atlas->set, 0,
                          NULL);

  float push_constants[2] = {pfonts_vk_screen_width, pfonts_vk_screen_height};
  vkCmdPushConstants(cmd, pfonts_vk_pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT,
                     0, sizeof(push_constants), push_constants);

  VkBuffer buffer = pfonts_vk_frames[pfonts_vk_current_frame].buffer;
  VkDeviceSize offset = 0;
  vkCmdBindVertexBuffers(cmd, 0, 1, &buffer, &offset);

  vkCmdDraw(cmd, count, 1, first, 0);
}

void pfonts_vulkan_end_text() {
  if (!pfonts_vk_ready || !pfonts_vk_is_batching)
    return;

  pfonts_vk_is_batching = 0;
  pfonts_vk_draw_run();
}

static void pfonts_vk_push_vertex(float x, float y, float u, float v,
                                  PColor color, float alpha) {
  if (pfonts_vk_vertex_count >= PFONTS_VULKAN_MAX_VERTICES) {
    if (!pfonts_vk_overflow_warned) {
      printf("pfonts_vulkan: vertex buffer is full, dropping the rest of "
             "this batch\n");
      pfonts_vk_overflow_warned = 1;
    }
    return;
  }

  PFontsVulkanVertex* vertex =
      &pfonts_vk_frames[pfonts_vk_current_frame].mapped[pfonts_vk_vertex_count++];

  vertex->x = x;
  vertex->y = y;
  vertex->u = u;
  vertex->v = v;
  vertex->r = color.r;
  vertex->g = color.g;
  vertex->b = color.b;
  vertex->a = alpha;
}

static void pfonts_vk_push_quad(float x0, float y0, float x1, float y1,
                                float u0, float v0, float u1, float v1,
                                PColor color, float alpha) {
  /* another font has another atlas, which takes a draw of its own */
  if (pfonts_vk_run_atlas != pfonts_atlas) {
    pfonts_vk_draw_run();
    pfonts_vk_run_atlas = pfonts_atlas;
  }

  pfonts_vk_push_vertex(x0, y0, u0, v0, color, alpha);
  pfonts_vk_push_vertex(x1, y0, u1, v0, color, alpha);
  pfonts_vk_push_vertex(x1, y1, u1, v1, color, alpha);

  pfonts_vk_push_vertex(x0, y0, u0, v0, color, alpha);
  pfonts_vk_push_vertex(x1, y1, u1, v1, color, alpha);
  pfonts_vk_push_vertex(x0, y1, u0, v1, color, alpha);
}

void pfonts_vulkan_draw_rect(PColor color, float x, float y, float width,
                             float height) {
  if (!pfonts_vk_ready || !pfonts_vk_is_batching)
    return;

  float x0 = floorf(x + 0.5f);
  float y0 = floorf(y + 0.5f);
  float x1 = floorf(x + width + 0.5f);
  float y1 = floorf(y + height + 0.5f);

  pfonts_vk_push_quad(x0, y0, x1, y1, pfonts_atlas->white_u,
                      pfonts_atlas->white_v, pfonts_atlas->white_u,
                      pfonts_atlas->white_v, color, 1.f);
}

static void pfonts_vk_push_block_element(const PFontsBlockElement* element,
                                         PColor color, float x,
                                         float baseline_y) {
  float cell_left = floorf(x + 0.5f);
  float cell_top = floorf(baseline_y - pfonts_get_ascent() + 0.5f);
  float cell_width = pfonts_get_cell_width();
  float cell_height = pfonts_get_cell_height();

  for (int i = 0; i < element->rect_count; i++) {
    const float* rect = element->rects[i];

    float x0 = cell_left + floorf(rect[0] * cell_width + 0.5f);
    float y0 = cell_top + floorf(rect[1] * cell_height + 0.5f);
    float x1 = cell_left + floorf(rect[2] * cell_width + 0.5f);
    float y1 = cell_top + floorf(rect[3] * cell_height + 0.5f);

    pfonts_vk_push_quad(x0, y0, x1, y1, pfonts_atlas->white_u,
                        pfonts_atlas->white_v, pfonts_atlas->white_u,
                        pfonts_atlas->white_v, color, element->alpha);
  }
}

void pfonts_vulkan_draw_glyph(uint32_t codepoint, PColor color, float x,
                              float baseline_y) {
  if (!pfonts_vk_ready || !pfonts_vk_is_batching)
    return;

  PFontsBlockElement element;

  if (pfonts_get_block_element(codepoint, &element)) {
    pfonts_vk_push_block_element(&element, color, x, baseline_y);
    return;
  }

  /* Rasterizing here (inside pfonts_atlas_get_glyph(), on first use) only
   * updates the CPU bitmap - a codepoint seen here for the first time will
   * not actually appear until the next pfonts_vulkan_sync_atlas(), since
   * that is the only place this backend is allowed to upload it. See the
   * comment at the top of vulkan.h. */
  PFontsGlyphInfo* glyph = pfonts_atlas_get_glyph(pfonts_atlas, codepoint);

  if (!glyph || glyph->bitmap_width == 0)
    return;

  float x0 = floorf(x + glyph->x_offset + 0.5f);
  float y0 = floorf(baseline_y + glyph->y_offset + 0.5f);
  float x1 = x0 + (float)glyph->bitmap_width;
  float y1 = y0 + (float)glyph->bitmap_height;

  pfonts_vk_push_quad(x0, y0, x1, y1, glyph->u0, glyph->v0, glyph->u1,
                      glyph->v1, color, 1.f);
}

/* Minimal UTF-8 decoder, same as opengl.c's: returns the codepoint and
 * advances *text past it. Not shared between the two because neither is
 * meant to be linked into a build that doesn't use that backend. */
static uint32_t pfonts_vk_utf8_next(const char** text) {
  const unsigned char* bytes = (const unsigned char*)*text;
  unsigned char first = bytes[0];

  int extra;
  uint32_t codepoint;

  if (first < 0x80) {
    *text += 1;
    return first;
  } else if ((first & 0xE0) == 0xC0) {
    extra = 1;
    codepoint = first & 0x1F;
  } else if ((first & 0xF0) == 0xE0) {
    extra = 2;
    codepoint = first & 0x0F;
  } else if ((first & 0xF8) == 0xF0) {
    extra = 3;
    codepoint = first & 0x07;
  } else {
    *text += 1;
    return 0xFFFD;
  }

  for (int i = 1; i <= extra; i++) {
    if ((bytes[i] & 0xC0) != 0x80) {
      *text += i;
      return 0xFFFD;
    }

    codepoint = (codepoint << 6) | (bytes[i] & 0x3F);
  }

  *text += extra + 1;

  return codepoint;
}

float pfonts_vulkan_draw_text(const char* utf8_text, PColor color, float x,
                              float baseline_y) {
  if (!utf8_text)
    return x;

  const char* cursor = utf8_text;
  float pen_x = x;

  while (*cursor) {
    uint32_t codepoint = pfonts_vk_utf8_next(&cursor);

    pfonts_vulkan_draw_glyph(codepoint, color, pen_x, baseline_y);

    pen_x += pfonts_get_glyph_advance(codepoint);
  }

  return pen_x;
}
