// shrink.c - see shrink.h. One pass per plane: the shader reads the raw words, so the full-size picture is never unpacked in memory.
#define _GNU_SOURCE
#include "shrink.h"
#include "shrink.vert.h"
#include "shrink.frag.h"
#include "whole.frag.h"
#include "wide.frag.h"
#include <vulkan/vulkan.h>
#include <drm/drm_fourcc.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FNS(X) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) X(CreateDevice) X(DestroyInstance) \
  X(DestroyDevice) X(GetDeviceQueue) X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
  X(CreateRenderPass) X(DestroyRenderPass) X(CreateGraphicsPipelines) X(DestroyPipeline) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(FreeDescriptorSets) \
  X(UpdateDescriptorSets) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(CreateFence) X(DestroyFence) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) \
  X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(GetMemoryFdPropertiesKHR) X(GetMemoryFdKHR) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
  X(GetImageSubresourceLayout) X(CreateImageView) X(DestroyImageView) X(CreateFramebuffer) X(DestroyFramebuffer) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdBeginRenderPass) \
  X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw) X(QueueSubmit) X(WaitForFences) X(ResetFences) X(DeviceWaitIdle) X(GetPhysicalDeviceFormatProperties2) X(MapMemory) X(CmdCopyImageToBuffer) X(CmdPipelineBarrier) X(InvalidateMappedMemoryRanges)
struct shr {
  void *lib; pthread_mutex_t m; VkInstance in; VkPhysicalDevice pd; VkDevice d; VkQueue q; VkDescriptorSetLayout sl; VkPipelineLayout pl; VkDescriptorPool dp; VkCommandPool cp; VkCommandBuffer cb; VkFence f;
  VkRenderPass rp[2][2]; VkPipeline pipe[2][2][2][2];                   /* [out 10][colour plane] and [half size][in 10][out 10][colour plane] */
  VkBuffer back; VkDeviceMemory backm; uint8_t *backp; size_t backn; int coherent;   /* for copying pictures back */
  VkRenderPass wrp; VkPipeline wide[2]; unsigned long runs, quick; double ms;
#define X(n) PFN_vk##n n;
  FNS(X)
#undef X
};
struct shr_src { VkBuffer b; VkDeviceMemory m; VkDescriptorSet s; };
struct target { VkImage im[2], wim[2]; VkDeviceMemory m[2]; VkImageView v[2], wv[2]; VkFramebuffer fb[2], wfb[2]; int wide; };   /* w..: the same memory seen as 64-bit dots */
struct push { float scale[2], off[2]; int32_t lo[2], hi[2], base, colh; };
#define T(n) .sType = VK_STRUCTURE_TYPE_##n
static const VkFormat fmt[2][2] = { { VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM }, { VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT } };   /* whole numbers: Mesa 24 cannot draw into R16_UNORM, and the bytes are the same */

static int pass(struct shr *s, VkFormat f, VkRenderPass *p) {
  VkAttachmentDescription at = { .format = f, .samples = 1, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
  VkAttachmentReference r = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }; VkSubpassDescription sp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &r };
  VkRenderPassCreateInfo rc = { T(RENDER_PASS_CREATE_INFO), .attachmentCount = 1, .pAttachments = &at, .subpassCount = 1, .pSubpasses = &sp };
  return s->CreateRenderPass(s->d, &rc, NULL, p);
}
static int pipeline(struct shr *s, VkShaderModule vs, VkShaderModule fs, const int32_t k[4], VkRenderPass rp, VkPipeline *p) {
  VkSpecializationMapEntry me[4] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 }, { 3, 12, 4 } }; VkSpecializationInfo si = { 4, me, 16, k };
  VkPipelineShaderStageCreateInfo st[2] = { { T(PIPELINE_SHADER_STAGE_CREATE_INFO), .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
    { T(PIPELINE_SHADER_STAGE_CREATE_INFO), .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main", .pSpecializationInfo = &si } };
  VkPipelineVertexInputStateCreateInfo vi = { T(PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO) }; VkPipelineInputAssemblyStateCreateInfo ia = { T(PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO), .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
  VkPipelineViewportStateCreateInfo vp = { T(PIPELINE_VIEWPORT_STATE_CREATE_INFO), .viewportCount = 1, .scissorCount = 1 };
  VkPipelineRasterizationStateCreateInfo rs = { T(PIPELINE_RASTERIZATION_STATE_CREATE_INFO), .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 };
  VkPipelineMultisampleStateCreateInfo ms = { T(PIPELINE_MULTISAMPLE_STATE_CREATE_INFO), .rasterizationSamples = 1 };
  VkPipelineColorBlendAttachmentState ba = { .colorWriteMask = 15 }; VkPipelineColorBlendStateCreateInfo cb = { T(PIPELINE_COLOR_BLEND_STATE_CREATE_INFO), .attachmentCount = 1, .pAttachments = &ba };
  VkDynamicState ds[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR }; VkPipelineDynamicStateCreateInfo dy = { T(PIPELINE_DYNAMIC_STATE_CREATE_INFO), .dynamicStateCount = 2, .pDynamicStates = ds };
  VkGraphicsPipelineCreateInfo pc = { T(GRAPHICS_PIPELINE_CREATE_INFO), .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
    .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = s->pl, .renderPass = rp };
  return s->CreateGraphicsPipelines(s->d, 0, 1, &pc, NULL, p);
}
static int module(struct shr *s, const uint32_t *code, size_t n, VkShaderModule *m) { VkShaderModuleCreateInfo a = { T(SHADER_MODULE_CREATE_INFO), .codeSize = n, .pCode = code }; return s->CreateShaderModule(s->d, &a, NULL, m); }
static int pipelines(struct shr *s) {
  VkShaderModule vs = 0, fs = 0, is = 0, ws = 0; int bad = module(s, shrink_vert, sizeof shrink_vert, &vs) || module(s, shrink_frag, sizeof shrink_frag, &fs) || module(s, whole_frag, sizeof whole_frag, &is) || module(s, wide_frag, sizeof wide_frag, &ws);
  for (int o = 0; o < 2 && !bad; o++) for (int uv = 0; uv < 2 && !bad; uv++) {
    bad = pass(s, fmt[o][uv], &s->rp[o][uv]);
    for (int i = 0; i < 4 && !bad; i++) bad = pipeline(s, vs, o ? is : fs, (int32_t[4]){ i & 1, uv, o, i >> 1 }, s->rp[o][uv], &s->pipe[i >> 1][i & 1][o][uv]);
  }
  if (!bad) bad = pass(s, VK_FORMAT_R16G16B16A16_UINT, &s->wrp);
  for (int uv = 0; uv < 2 && !bad; uv++) bad = pipeline(s, vs, ws, (int32_t[4]){ 1, uv, 1, 1 }, s->wrp, &s->wide[uv]);
  if (vs) s->DestroyShaderModule(s->d, vs, NULL);
  if (fs) s->DestroyShaderModule(s->d, fs, NULL);
  if (is) s->DestroyShaderModule(s->d, is, NULL);
  if (ws) s->DestroyShaderModule(s->d, ws, NULL);
  return bad;
}

struct shr *shr_open(void) {
  struct shr *s = calloc(1, sizeof *s); if (!s) return NULL;
  pthread_mutex_init(&s->m, NULL); s->lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL); if (!s->lib) goto bad;
  PFN_vkGetInstanceProcAddr gp = (PFN_vkGetInstanceProcAddr)dlsym(s->lib, "vkGetInstanceProcAddr"); if (!gp) goto bad;
  PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gp(NULL, "vkCreateInstance"); if (!ci) goto bad;
  VkApplicationInfo ai = { T(APPLICATION_INFO), .apiVersion = VK_API_VERSION_1_1 }; VkInstanceCreateInfo ic = { T(INSTANCE_CREATE_INFO), .pApplicationInfo = &ai };
  if (ci(&ic, NULL, &s->in)) goto bad;
#define X(n) if (!(s->n = (PFN_vk##n)gp(s->in, "vk" #n))) goto bad;
  FNS(X)
#undef X
  VkPhysicalDevice pd[8]; uint32_t n = 8; if (s->EnumeratePhysicalDevices(s->in, &n, pd) < 0) goto bad;
  for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties p; s->GetPhysicalDeviceProperties(pd[i], &p); if (!strncmp(p.deviceName, "V3D", 3)) s->pd = pd[i]; }
  if (!s->pd) goto bad;
  for (int k = 0; k < 5; k++) {                                          /* never draw into something the driver does not offer: that hangs the graphics chip */
    VkFormat f = k < 4 ? fmt[k >> 1][k & 1] : VK_FORMAT_R16G16B16A16_UINT; VkDrmFormatModifierPropertiesEXT m[8]; VkDrmFormatModifierPropertiesListEXT l = { T(DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT), .drmFormatModifierCount = 8, .pDrmFormatModifierProperties = m };
    VkFormatProperties2 q = { T(FORMAT_PROPERTIES_2), .pNext = &l }; s->GetPhysicalDeviceFormatProperties2(s->pd, f, &q); int ok = 0;
    for (uint32_t i = 0; i < l.drmFormatModifierCount; i++) ok |= m[i].drmFormatModifier == DRM_FORMAT_MOD_BROADCOM_UIF && m[i].drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if (!ok) goto bad;
  }
  float one = 1; VkDeviceQueueCreateInfo qc = { T(DEVICE_QUEUE_CREATE_INFO), .queueCount = 1, .pQueuePriorities = &one };
  const char *ex[] = { "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier", "VK_KHR_image_format_list" };
  VkDeviceCreateInfo dc = { T(DEVICE_CREATE_INFO), .queueCreateInfoCount = 1, .pQueueCreateInfos = &qc, .enabledExtensionCount = 4, .ppEnabledExtensionNames = ex };
  if (s->CreateDevice(s->pd, &dc, NULL, &s->d)) goto bad;
  s->GetDeviceQueue(s->d, 0, 0, &s->q);
  VkDescriptorSetLayoutBinding b = { .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
  VkDescriptorSetLayoutCreateInfo lc = { T(DESCRIPTOR_SET_LAYOUT_CREATE_INFO), .bindingCount = 1, .pBindings = &b }; VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(struct push) };
  if (s->CreateDescriptorSetLayout(s->d, &lc, NULL, &s->sl)) goto bad;
  VkPipelineLayoutCreateInfo pc = { T(PIPELINE_LAYOUT_CREATE_INFO), .setLayoutCount = 1, .pSetLayouts = &s->sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
  VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 128 }; VkDescriptorPoolCreateInfo dp = { T(DESCRIPTOR_POOL_CREATE_INFO), .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = 128, .poolSizeCount = 1, .pPoolSizes = &ps };
  VkCommandPoolCreateInfo cc = { T(COMMAND_POOL_CREATE_INFO), .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT }; VkFenceCreateInfo fc = { T(FENCE_CREATE_INFO) };
  if (s->CreatePipelineLayout(s->d, &pc, NULL, &s->pl) || s->CreateDescriptorPool(s->d, &dp, NULL, &s->dp) || s->CreateCommandPool(s->d, &cc, NULL, &s->cp) || s->CreateFence(s->d, &fc, NULL, &s->f)) goto bad;
  VkCommandBufferAllocateInfo ca = { T(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = s->cp, .commandBufferCount = 1 };
  if (s->AllocateCommandBuffers(s->d, &ca, &s->cb) || pipelines(s)) goto bad;
  return s;
bad:
  shr_close(s); return NULL;
}
void shr_close(struct shr *s) {
  if (!s) return;
  if (s->runs && getenv("RPIHEVC_STATS")) fprintf(stderr, "rpihevc: %lu pictures made smaller, %lu the quick way, %.2f ms each\n", s->runs, s->quick, s->ms / s->runs);
  if (s->d) {
    s->DeviceWaitIdle(s->d);
    for (int o = 0; o < 2; o++) for (int u = 0; u < 2; u++) { for (int i = 0; i < 4; i++) if (s->pipe[i >> 1][i & 1][o][u]) s->DestroyPipeline(s->d, s->pipe[i >> 1][i & 1][o][u], NULL); if (s->rp[o][u]) s->DestroyRenderPass(s->d, s->rp[o][u], NULL); }
    for (int u = 0; u < 2; u++) if (s->wide[u]) s->DestroyPipeline(s->d, s->wide[u], NULL);
    if (s->wrp) s->DestroyRenderPass(s->d, s->wrp, NULL);
    if (s->back) s->DestroyBuffer(s->d, s->back, NULL);
    if (s->backm) s->FreeMemory(s->d, s->backm, NULL);
    if (s->f) s->DestroyFence(s->d, s->f, NULL);
    if (s->cp) s->DestroyCommandPool(s->d, s->cp, NULL);
    if (s->dp) s->DestroyDescriptorPool(s->d, s->dp, NULL);
    if (s->pl) s->DestroyPipelineLayout(s->d, s->pl, NULL);
    if (s->sl) s->DestroyDescriptorSetLayout(s->d, s->sl, NULL);
    s->DestroyDevice(s->d, NULL);
  }
  if (s->in && s->DestroyInstance) s->DestroyInstance(s->in, NULL);
  if (s->lib) dlclose(s->lib);
  pthread_mutex_destroy(&s->m); free(s);
}

static int bit(uint32_t b) { for (int i = 0; i < 32; i++) if (b >> i & 1) return i; return -1; }

struct shr_src *shr_import(struct shr *s, int fd, size_t size) {
  struct shr_src *r = calloc(1, sizeof *r); if (!r) return NULL;
  int f = fcntl(fd, F_DUPFD_CLOEXEC, 3); pthread_mutex_lock(&s->m);
  VkMemoryFdPropertiesKHR fp = { T(MEMORY_FD_PROPERTIES_KHR) }; VkMemoryRequirements q;
  VkExternalMemoryBufferCreateInfo xb = { T(EXTERNAL_MEMORY_BUFFER_CREATE_INFO), .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
  VkBufferCreateInfo bc = { T(BUFFER_CREATE_INFO), .pNext = &xb, .size = size % 4096 ? size : size - 4, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
  /* Mesa wants 256 spare bytes behind a buffer that ends exactly with a page (it may read ahead there), and the video chip's pictures do. Four bytes
     less avoids that; the shader still reaches the last word, because it reads the memory itself and nothing on this chip checks the length. */
  if (f < 0 || s->GetMemoryFdPropertiesKHR(s->d, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, f, &fp) || s->CreateBuffer(s->d, &bc, NULL, &r->b)) goto bad;
  s->GetBufferMemoryRequirements(s->d, r->b, &q); int t = bit(q.memoryTypeBits & fp.memoryTypeBits); if (t < 0 || q.size > ((size + 4095) & ~(size_t)4095)) goto bad;
  VkMemoryDedicatedAllocateInfo de = { T(MEMORY_DEDICATED_ALLOCATE_INFO), .buffer = r->b }; VkImportMemoryFdInfoKHR im = { T(IMPORT_MEMORY_FD_INFO_KHR), .pNext = &de, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = f };
  VkMemoryAllocateInfo ma = { T(MEMORY_ALLOCATE_INFO), .pNext = &im, .allocationSize = size, .memoryTypeIndex = t };
  { VkResult v = s->AllocateMemory(s->d, &ma, NULL, &r->m); if (v) { if (getenv("RPIHEVC_STATS")) fprintf(stderr, "rpihevc: import of %zu bytes: %d\n", size, v); goto bad; } }
  f = -1;                                                                /* Vulkan owns it now */
  if (s->BindBufferMemory(s->d, r->b, r->m, 0)) goto bad;
  VkDescriptorSetAllocateInfo da = { T(DESCRIPTOR_SET_ALLOCATE_INFO), .descriptorPool = s->dp, .descriptorSetCount = 1, .pSetLayouts = &s->sl }; if (s->AllocateDescriptorSets(s->d, &da, &r->s)) goto bad;
  VkDescriptorBufferInfo bi = { r->b, 0, VK_WHOLE_SIZE }; VkWriteDescriptorSet w = { T(WRITE_DESCRIPTOR_SET), .dstSet = r->s, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi };
  s->UpdateDescriptorSets(s->d, 1, &w, 0, NULL); pthread_mutex_unlock(&s->m); return r;
bad:
  if (f >= 0) close(f);
  pthread_mutex_unlock(&s->m); shr_forget(s, r); return NULL;
}
void shr_forget(struct shr *s, struct shr_src *r) {
  if (!s || !r) return;
  pthread_mutex_lock(&s->m); if (r->s) s->FreeDescriptorSets(s->d, s->dp, 1, &r->s);
  if (r->b) s->DestroyBuffer(s->d, r->b, NULL);
  if (r->m) s->FreeMemory(s->d, r->m, NULL);
  pthread_mutex_unlock(&s->m); free(r);
}

/* the same memory once more, as a picture of 64-bit dots: half as many rows, each twice as long. Only when the driver lays both out alike; otherwise the ordinary way is used. */
static int wide_view(struct shr *s, struct shr_dst *o, struct target *t, int i) {
  uint32_t w = o->w / 2, h = o->h / (i ? 4 : 2); VkSubresourceLayout l; VkMemoryRequirements q;
  VkImageDrmFormatModifierListCreateInfoEXT ml = { T(IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT), .drmFormatModifierCount = 1, .pDrmFormatModifiers = &o->mod };
  VkExternalMemoryImageCreateInfo xi = { T(EXTERNAL_MEMORY_IMAGE_CREATE_INFO), .pNext = &ml, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
  VkImageCreateInfo ic = { T(IMAGE_CREATE_INFO), .pNext = &xi, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_UINT, .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = 1,
    .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT };
  if (s->CreateImage(s->d, &ic, NULL, &t->wim[i])) return 0;
  VkImageSubresource sr = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 }; s->GetImageSubresourceLayout(s->d, t->wim[i], &sr, &l); s->GetImageMemoryRequirements(s->d, t->wim[i], &q);
  if (l.rowPitch != o->pitch[i] * 2ull || l.offset != o->off[i] || q.size > o->size[i] || s->BindImageMemory(s->d, t->wim[i], t->m[i], 0)) return 0;
  VkImageViewCreateInfo vc = { T(IMAGE_VIEW_CREATE_INFO), .image = t->wim[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ic.format, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
  if (s->CreateImageView(s->d, &vc, NULL, &t->wv[i])) return 0;
  VkFramebufferCreateInfo fc = { T(FRAMEBUFFER_CREATE_INFO), .renderPass = s->wrp, .attachmentCount = 1, .pAttachments = &t->wv[i], .width = w, .height = h, .layers = 1 };
  return !s->CreateFramebuffer(s->d, &fc, NULL, &t->wfb[i]);
}
int shr_target(struct shr *s, struct shr_dst *o) {
  struct target *t = calloc(1, sizeof *t); if (!t) return -1;
  o->p = t; o->fd[0] = o->fd[1] = -1; o->mod = DRM_FORMAT_MOD_BROADCOM_UIF; pthread_mutex_lock(&s->m); int bad = 0;
  for (int i = 0; i < 2 && !bad; i++) {
    uint32_t w = i ? (o->w + 1) / 2 : o->w, h = i ? (o->h + 1) / 2 : o->h; VkMemoryRequirements q; VkSubresourceLayout l;
    VkImageDrmFormatModifierListCreateInfoEXT ml = { T(IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT), .drmFormatModifierCount = 1, .pDrmFormatModifiers = &o->mod };
    VkExternalMemoryImageCreateInfo xi = { T(EXTERNAL_MEMORY_IMAGE_CREATE_INFO), .pNext = &ml, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkImageCreateInfo ic = { T(IMAGE_CREATE_INFO), .pNext = &xi, .imageType = VK_IMAGE_TYPE_2D, .format = fmt[!!o->ten][i], .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = 1,
      .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    if ((bad = s->CreateImage(s->d, &ic, NULL, &t->im[i]))) break;
    s->GetImageMemoryRequirements(s->d, t->im[i], &q);
    VkMemoryDedicatedAllocateInfo de = { T(MEMORY_DEDICATED_ALLOCATE_INFO), .image = t->im[i] }; VkExportMemoryAllocateInfo xa = { T(EXPORT_MEMORY_ALLOCATE_INFO), .pNext = &de, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkMemoryAllocateInfo ma = { T(MEMORY_ALLOCATE_INFO), .pNext = &xa, .allocationSize = q.size, .memoryTypeIndex = bit(q.memoryTypeBits) };
    if ((bad = s->AllocateMemory(s->d, &ma, NULL, &t->m[i])) || (bad = s->BindImageMemory(s->d, t->im[i], t->m[i], 0))) break;
    VkImageSubresource sr = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 }; s->GetImageSubresourceLayout(s->d, t->im[i], &sr, &l); o->off[i] = l.offset; o->pitch[i] = l.rowPitch; o->size[i] = q.size;
    VkImageViewCreateInfo vc = { T(IMAGE_VIEW_CREATE_INFO), .image = t->im[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ic.format, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    if ((bad = s->CreateImageView(s->d, &vc, NULL, &t->v[i]))) break;
    VkFramebufferCreateInfo fc = { T(FRAMEBUFFER_CREATE_INFO), .renderPass = s->rp[!!o->ten][i], .attachmentCount = 1, .pAttachments = &t->v[i], .width = w, .height = h, .layers = 1 };
    VkMemoryGetFdInfoKHR gf = { T(MEMORY_GET_FD_INFO_KHR), .memory = t->m[i], .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    bad = s->CreateFramebuffer(s->d, &fc, NULL, &t->fb[i]) || s->GetMemoryFdKHR(s->d, &gf, &o->fd[i]);
  }
  if (!bad && o->ten && !(o->w % 16) && !(o->h % 8)) t->wide = wide_view(s, o, t, 0) && wide_view(s, o, t, 1);
  pthread_mutex_unlock(&s->m); if (bad) shr_drop(s, o);
  return bad ? -1 : 0;
}
void shr_drop(struct shr *s, struct shr_dst *o) {
  struct target *t = o->p; if (!t) return;
  pthread_mutex_lock(&s->m);
  for (int i = 0; i < 2; i++) {
    if (t->wfb[i]) s->DestroyFramebuffer(s->d, t->wfb[i], NULL);
    if (t->wv[i]) s->DestroyImageView(s->d, t->wv[i], NULL);
    if (t->wim[i]) s->DestroyImage(s->d, t->wim[i], NULL);
    if (t->fb[i]) s->DestroyFramebuffer(s->d, t->fb[i], NULL);
    if (t->v[i]) s->DestroyImageView(s->d, t->v[i], NULL);
    if (t->im[i]) s->DestroyImage(s->d, t->im[i], NULL);
    if (t->m[i]) s->FreeMemory(s->d, t->m[i], NULL);
    if (o->fd[i] >= 0) close(o->fd[i]);
    o->fd[i] = -1;
  }
  pthread_mutex_unlock(&s->m); free(t); o->p = NULL;
}

static int submit(struct shr *s) {
  VkSubmitInfo si = { T(SUBMIT_INFO), .commandBufferCount = 1, .pCommandBuffers = &s->cb }; int bad = s->QueueSubmit(s->q, 1, &si, s->f); if (bad) return bad;
  if ((bad = s->WaitForFences(s->d, 1, &s->f, 1, 2000000000ull))) s->DeviceWaitIdle(s->d);
  s->ResetFences(s->d, 1, &s->f); return bad;
}

int shr_read(struct shr *s, struct shr_dst *o, uint8_t *const plane[2], const uint32_t pitch[2], int w, int h) {
  struct target *t = o->p; size_t px = o->ten ? 2 : 1, row = (size_t)((o->w + 1) & ~1) * px, first = row * o->h, all = first + row * ((o->h + 1) / 2); if (!t || w > o->w || h > o->h) return -1;
  pthread_mutex_lock(&s->m); int bad = 0;
  if (s->backn < all) {
    if (s->back) s->DestroyBuffer(s->d, s->back, NULL);
    if (s->backm) s->FreeMemory(s->d, s->backm, NULL);
    s->back = 0; s->backm = 0; s->backn = 0;
    VkBufferCreateInfo bc = { T(BUFFER_CREATE_INFO), .size = all, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT }; VkMemoryRequirements q; VkPhysicalDeviceMemoryProperties mp; s->GetPhysicalDeviceMemoryProperties(s->pd, &mp);
    if ((bad = s->CreateBuffer(s->d, &bc, NULL, &s->back))) goto out;
    s->GetBufferMemoryRequirements(s->d, s->back, &q); int k = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if (q.memoryTypeBits >> i & 1 && mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT && (k < 0 || mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) k = i;
    VkMemoryAllocateInfo ma = { T(MEMORY_ALLOCATE_INFO), .allocationSize = q.size, .memoryTypeIndex = k };
    if ((bad = k < 0 || s->AllocateMemory(s->d, &ma, NULL, &s->backm) || s->BindBufferMemory(s->d, s->back, s->backm, 0) || s->MapMemory(s->d, s->backm, 0, VK_WHOLE_SIZE, 0, (void **)&s->backp))) goto out;
    s->coherent = !!(mp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT); s->backn = all;
  }
  VkCommandBufferBeginInfo bi = { T(COMMAND_BUFFER_BEGIN_INFO), .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT }; if ((bad = s->BeginCommandBuffer(s->cb, &bi))) goto out;
  for (int i = 0; i < 2; i++) {
    VkBufferImageCopy c = { .bufferOffset = i ? first : 0, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { i ? (o->w + 1) / 2 : o->w, i ? (o->h + 1) / 2 : o->h, 1 }, .bufferRowLength = i ? (o->w + 1) / 2 : (o->w + 1) & ~1 };
    s->CmdCopyImageToBuffer(s->cb, t->im[i], VK_IMAGE_LAYOUT_GENERAL, s->back, 1, &c);
  }
  VkMemoryBarrier mb = { T(MEMORY_BARRIER), .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT }; s->CmdPipelineBarrier(s->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
  if ((bad = s->EndCommandBuffer(s->cb)) || (bad = submit(s))) goto out;
  if (!s->coherent) { VkMappedMemoryRange mr = { T(MAPPED_MEMORY_RANGE), .memory = s->backm, .size = VK_WHOLE_SIZE }; s->InvalidateMappedMemoryRanges(s->d, 1, &mr); }
  for (int y = 0; y < h; y++) memcpy(plane[0] + (size_t)y * pitch[0], s->backp + y * row, w * px);
  for (int y = 0; y < (h + 1) / 2; y++) memcpy(plane[1] + (size_t)y * pitch[1], s->backp + first + y * row, (size_t)((w + 1) & ~1) * px);
out:
  pthread_mutex_unlock(&s->m); return bad ? -1 : 0;
}

int shr_run(struct shr *s, struct shr_src *r, struct shr_dst *o, const struct shr_job *j) {
  struct target *t = o->p; int ten = !!o->ten;
  pthread_mutex_lock(&s->m);
  VkCommandBufferBeginInfo bi = { T(COMMAND_BUFFER_BEGIN_INFO), .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT }; int bad = s->BeginCommandBuffer(s->cb, &bi);
  int half = !j->x && !j->y && j->w == o->w * 2 && j->h == o->h * 2 && !(o->w & 1) && !(o->h & 1); struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
  float sx = (float)j->w / o->w, sy = (float)j->h / o->h;
  for (int i = 0; i < 2 && !bad; i++) {
    uint32_t w = i ? (o->w + 1) / 2 : o->w, h = i ? (o->h + 1) / 2 : o->h; int k = i + 1;
    /* colour samples sit above the left one of their two brightness samples; keep them there */
    struct push p = { { sx, sy }, { (float)j->x / k + (i ? -0.25f * sx - 0.25f : -0.5f), (float)j->y / k - 0.5f }, { j->x / k, j->y / k }, { (j->x + j->w + i) / k - 1, (j->y + j->h + i) / k - 1 }, i ? j->uv / 4 : 0, j->colh };
    int wide = half && j->ten && t->wide; if (wide) { w = o->w / 2; h = o->h / (i ? 4 : 2); }
    VkRenderPassBeginInfo rb = { T(RENDER_PASS_BEGIN_INFO), .renderPass = wide ? s->wrp : s->rp[ten][i], .framebuffer = wide ? t->wfb[i] : t->fb[i], .renderArea = { { 0, 0 }, { w, h } } }; VkViewport vp = { 0, 0, w, h, 0, 1 };
    s->CmdBeginRenderPass(s->cb, &rb, VK_SUBPASS_CONTENTS_INLINE); s->CmdBindPipeline(s->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, wide ? s->wide[i] : s->pipe[half][!!j->ten][ten][i]);
    s->CmdBindDescriptorSets(s->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pl, 0, 1, &r->s, 0, NULL); s->CmdPushConstants(s->cb, s->pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    s->CmdSetViewport(s->cb, 0, 1, &vp); s->CmdSetScissor(s->cb, 0, 1, &rb.renderArea); s->CmdDraw(s->cb, 3, 1, 0, 0); s->CmdEndRenderPass(s->cb);
  }
  if (!bad) bad = s->EndCommandBuffer(s->cb);
  if (!bad) bad = submit(s);
  clock_gettime(CLOCK_MONOTONIC, &t1); s->runs++; s->quick += half && j->ten && t->wide; s->ms += (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
  pthread_mutex_unlock(&s->m); return bad ? -1 : 0;
}
