// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Runs in a Linux system: does the GPU really do what the driver (the first
 * argument, a file) tells it? Counts, clears and draws, and looks at each result.
 * The output is as that of gpu_check.c.
 */
#include <dlfcn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "vk_check_spv.h"

#define FUNCS \
	F(CreateDevice) F(GetPhysicalDeviceProperties) F(GetPhysicalDeviceMemoryProperties) F(EnumeratePhysicalDevices)
#define DFUNCS \
	F(GetDeviceQueue) F(CreateBuffer) F(GetBufferMemoryRequirements) F(AllocateMemory) F(BindBufferMemory) F(MapMemory) \
	F(CreateImage) F(GetImageMemoryRequirements) F(BindImageMemory) F(CreateImageView) F(CreateCommandPool) F(AllocateCommandBuffers) \
	F(BeginCommandBuffer) F(EndCommandBuffer) F(CmdFillBuffer) F(CmdPipelineBarrier) F(CmdClearColorImage) F(CmdCopyImageToBuffer) \
	F(CreateShaderModule) F(CreateDescriptorSetLayout) F(CreatePipelineLayout) F(CreateComputePipelines) F(CreateGraphicsPipelines) \
	F(CreateDescriptorPool) F(AllocateDescriptorSets) F(UpdateDescriptorSets) F(CmdBindPipeline) F(CmdBindDescriptorSets) F(CmdDispatch) \
	F(CreateRenderPass) F(CreateFramebuffer) F(CmdBeginRenderPass) F(CmdEndRenderPass) F(CmdDraw) \
	F(CreateFence) F(ResetFences) F(QueueSubmit) F(WaitForFences) F(DeviceWaitIdle)
#define F(n) static PFN_vk##n n;
FUNCS DFUNCS
#undef F

#define W 1024
#define H 512

static VkDevice dev;
static VkPhysicalDevice phy;
static VkQueue queue;
static VkCommandBuffer cmd;
static VkFence fence;
static int bad;

static bool say(bool ok, const char *what, const char *more, ...)
{
	va_list a;

	printf("%s\t%s", ok ? "ok" : "no", what);
	if (more) {
		putchar('\t');
		va_start(a, more);
		vprintf(more, a);
		va_end(a);
	}
	putchar('\n');
	fflush(stdout);
	bad += !ok;
	return ok;
}

/* What else can be done without it? */
static void must(VkResult r, const char *what)
{
	if (r == VK_SUCCESS)
		return;
	say(false, what, "error %d", r);
	puts("end\tnot all of it works");
	exit(0);
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static VkDeviceMemory memory(VkMemoryRequirements r, VkMemoryPropertyFlags want)
{
	VkPhysicalDeviceMemoryProperties p;
	VkMemoryAllocateInfo a = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size };
	VkDeviceMemory m;

	GetPhysicalDeviceMemoryProperties(phy, &p);
	while (a.memoryTypeIndex < p.memoryTypeCount &&
	       (!(r.memoryTypeBits >> a.memoryTypeIndex & 1) || (p.memoryTypes[a.memoryTypeIndex].propertyFlags & want) != want))
		a.memoryTypeIndex++;
	must(a.memoryTypeIndex < p.memoryTypeCount ? AllocateMemory(dev, &a, NULL, &m) : VK_ERROR_FEATURE_NOT_PRESENT, "Memory of the GPU");
	return m;
}

static void begin(void)
{
	VkCommandBufferBeginInfo b = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };

	must(BeginCommandBuffer(cmd, &b), "Write down work");
}

static void submit(void)
{
	VkSubmitInfo s = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };

	ResetFences(dev, 1, &fence);
	must(QueueSubmit(queue, 1, &s, fence), "Give the GPU work");
	must(WaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull), "The GPU gets done");
}

static void done(void)
{
	VkMemoryBarrier m = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };

	CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, NULL, 0, NULL);
	must(EndCommandBuffer(cmd), "Write down work");
	submit();
}

static VkShaderModule shader(const uint32_t *code, size_t size)
{
	VkShaderModuleCreateInfo i = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code };
	VkShaderModule m;

	must(CreateShaderModule(dev, &i, NULL, &m), "Programs for the GPU");
	return m;
}

int main(int argc, char **argv)
{
	void *lib = argc > 1 ? dlopen(argv[1], RTLD_NOW) : NULL;
	PFN_vkGetInstanceProcAddr gipa = lib ? (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr") : NULL;
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
	VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
	VkInstance inst;
	VkPhysicalDeviceProperties prop;
	uint32_t n = 1;

	alarm(50);
	if (!say(gipa != NULL, "The driver", gipa ? NULL : "%s", lib ? "no driver" : dlerror()))
		return 0;
	must(((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ii, NULL, &inst), "The driver starts");
#define F(n) n = (PFN_vk##n)gipa(inst, "vk" #n);
	FUNCS
	VkResult r = EnumeratePhysicalDevices(inst, &n, &phy);
	must(r < 0 ? r : n ? VK_SUCCESS : VK_ERROR_INCOMPATIBLE_DRIVER, "The driver finds the GPU");
	GetPhysicalDeviceProperties(phy, &prop);
	say(true, "The driver finds the GPU", "%s", prop.deviceName);

	float one = 1;
	VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one };
	VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
	must(CreateDevice(phy, &di, NULL, &dev), "The GPU is ours");
	PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
#undef F
#define F(n) n = (PFN_vk##n)gdpa(dev, "vk" #n);
	DFUNCS
	GetDeviceQueue(dev, 0, 0, &queue);
	VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
	VkCommandPool pool;
	must(CreateCommandPool(dev, &pi, NULL, &pool), "The GPU is ours");
	VkCommandBufferAllocateInfo ci = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 };
	must(AllocateCommandBuffers(dev, &ci, &cmd), "The GPU is ours");
	VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	must(CreateFence(dev, &fi, NULL, &fence), "The GPU is ours");
	say(true, "The GPU is ours", NULL);

	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = W * H * 4,
		.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
	VkBuffer buf;
	VkMemoryRequirements mr;
	uint32_t *p, wrong = 0;
	must(CreateBuffer(dev, &bi, NULL, &buf), "Memory of the GPU");
	GetBufferMemoryRequirements(dev, buf, &mr);
	VkDeviceMemory bm = memory(mr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	must(BindBufferMemory(dev, buf, bm, 0), "Memory of the GPU");
	must(MapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, (void **)&p), "Memory of the GPU");
	memset(p, 0, W * H * 4);
	begin();
	CmdFillBuffer(cmd, buf, 0, VK_WHOLE_SIZE, 0x5a11ed00);
	done();
	for (int i = 0; i < W * H; i++)
		wrong += p[i] != 0x5a11ed00;
	say(!wrong, "It fills memory", wrong ? "%u of %u wrong" : NULL, wrong, W * H);

	/* the same work again and again */
	double t = now();
	for (int i = 0; i < 300; i++)
		submit();
	say(true, "There and back", "%.0f \302\265s", (now() - t) / 300);

	/* count */
	VkDescriptorSetLayoutBinding lb = { .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
	VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &lb };
	VkDescriptorSetLayout sl;
	must(CreateDescriptorSetLayout(dev, &li, NULL, &sl), "Programs for the GPU");
	VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl };
	VkPipelineLayout pl;
	must(CreatePipelineLayout(dev, &pli, NULL, &pl), "Programs for the GPU");
	VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl, .basePipelineIndex = -1,
		.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader(sq_comp, sizeof(sq_comp)), .pName = "main" } };
	VkPipeline cp;
	must(CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, NULL, &cp), "Programs for the GPU");
	VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
	VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
	VkDescriptorPool dp;
	must(CreateDescriptorPool(dev, &dpi, NULL, &dp), "Programs for the GPU");
	VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &sl };
	VkDescriptorSet ds;
	must(AllocateDescriptorSets(dev, &dai, &ds), "Programs for the GPU");
	VkDescriptorBufferInfo dbi = { buf, 0, VK_WHOLE_SIZE };
	VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi };
	UpdateDescriptorSets(dev, 1, &wr, 0, NULL);
	begin();
	CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp);
	CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
	CmdDispatch(cmd, W * H / 64, 1, 1);
	done();
	wrong = 0;
	for (uint32_t i = 0; i < W * H; i++)
		wrong += p[i] != i * i + 7;
	say(!wrong, "It runs programs", wrong ? "%u of %u wrong" : NULL, wrong, W * H);

	/* draw */
	VkImageCreateInfo imi = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
		.extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = 1,
		.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
	VkImage img;
	must(CreateImage(dev, &imi, NULL, &img), "A picture");
	GetImageMemoryRequirements(dev, img, &mr);
	must(BindImageMemory(dev, img, memory(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0), "A picture");
	VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = imi.format, .subresourceRange = all };
	VkImageView view;
	must(CreateImageView(dev, &vi, NULL, &view), "A picture");
	VkAttachmentDescription ad = { .format = imi.format, .samples = 1, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
	VkAttachmentReference ar = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkSubpassDescription sd = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ar };
	VkSubpassDependency dep = { 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0 };
	VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ad, .subpassCount = 1, .pSubpasses = &sd,
		.dependencyCount = 1, .pDependencies = &dep };
	VkRenderPass rp;
	must(CreateRenderPass(dev, &rpi, NULL, &rp), "A picture");
	VkFramebufferCreateInfo fbi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp, .attachmentCount = 1, .pAttachments = &view, .width = W, .height = H, .layers = 1 };
	VkFramebuffer fb;
	must(CreateFramebuffer(dev, &fbi, NULL, &fb), "A picture");
	VkPipelineShaderStageCreateInfo st[2] = {
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader(tri_vert, sizeof(tri_vert)), .pName = "main" },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader(tri_frag, sizeof(tri_frag)), .pName = "main" } };
	VkPipelineVertexInputStateCreateInfo vis = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo ias = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
	VkViewport vp = { 0, 0, W, H, 0, 1 };
	VkRect2D sc = { { 0, 0 }, { W, H } };
	VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
	VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1 };
	VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1 };
	VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 15 };
	VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
	VkGraphicsPipelineCreateInfo gpi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st, .pVertexInputState = &vis, .pInputAssemblyState = &ias,
		.pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb, .layout = pl, .renderPass = rp, .basePipelineIndex = -1 };
	VkPipeline gp;
	must(CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &gp), "Programs for the GPU");
	VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };
	VkImageMemoryBarrier ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .image = img, .subresourceRange = all };
	VkClearColorValue red = { .float32 = { 1, 0, 0, 1 } };
	begin();
	CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
	CmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &all);
	ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
	CmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
	done();
	wrong = 0;
	for (uint32_t i = 0; i < W * H; i++)
		wrong += p[i] != 0xff0000ff;
	say(!wrong, "It colours a picture", wrong ? "%u of %u wrong" : NULL, wrong, W * H);

	VkClearValue cv = { .color = red };
	VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb, .renderArea = sc, .clearValueCount = 1, .pClearValues = &cv };
	begin();
	CmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
	CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gp);
	CmdDraw(cmd, 3, 1, 0, 0);
	CmdEndRenderPass(cmd);
	CmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
	done();
	wrong = 0;
	for (uint32_t y = 0; y < H; y++)
		for (uint32_t x = 0; x < W; x++)
			wrong += p[y * W + x] != ((x ^ y) & 16 ? 0xff0000ff : 0xffff0000 | (y & 255) << 8 | (x & 255));
	say(!wrong, "It draws", wrong ? "%u of %u wrong" : NULL, wrong, W * H);
	t = now();
	for (int i = 0; i < 200; i++)
		submit();
	say(true, "A picture, drawn and copied", "%.0f \302\265s", (now() - t) / 200);
	DeviceWaitIdle(dev);
	puts(bad ? "end\tnot all of it works" : "end\tall of it works");
	fflush(stdout);
	_exit(0);
}
