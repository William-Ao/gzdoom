/*
**  Vulkan backend
**  Copyright (c) 2016-2020 Magnus Norddahl
**
**  This software is provided 'as-is', without any express or implied
**  warranty.  In no event will the authors be held liable for any damages
**  arising from the use of this software.
**
**  Permission is granted to anyone to use this software for any purpose,
**  including commercial applications, and to alter it and redistribute it
**  freely, subject to the following restrictions:
**
**  1. The origin of this software must not be misrepresented; you must not
**     claim that you wrote the original software. If you use this software
**     in a product, an acknowledgment in the product documentation would be
**     appreciated but is not required.
**  2. Altered source versions must be plainly marked as such, and must not be
**     misrepresented as being the original software.
**  3. This notice may not be removed or altered from any source distribution.
**
*/

#include <zvulkan/vulkanobjects.h>

#include <inttypes.h>
#include <vector>

#include "v_video.h"
#include "m_png.h"

#include "r_videoscale.h"
#include "i_time.h"
#include "v_text.h"
#include "version.h"
#include "v_draw.h"

#include "hw_clock.h"
#include "hw_vrmodes.h"
#include "hw_cvars.h"
#include "hw_skydome.h"
#include "hwrenderer/data/hw_viewpointbuffer.h"
#include "flatvertices.h"
#include "hwrenderer/data/shaderuniforms.h"
#include "hw_lightbuffer.h"
#include "hw_bonebuffer.h"
#include "dgpu_openxr_session.h"
#include "dgpu_handoff.h"

#include <chrono>
EXTERN_CVAR(Int, vr_mode)
EXTERN_CVAR(Int, vr_target_hz)
CVAR(Float, vr_xr_refresh, 0.f, 0)
EXTERN_CVAR(Bool, vr_auto_scale)
bool VRSceneTimingEnabled();

#include "vk_renderdevice.h"
#include "vk_hwbuffer.h"
#include "vulkan/renderer/vk_renderstate.h"
#include "vulkan/renderer/vk_renderpass.h"
#include "vulkan/renderer/vk_descriptorset.h"
#include "vulkan/renderer/vk_streambuffer.h"
#include "vulkan/renderer/vk_postprocess.h"
#include "vulkan/renderer/vk_raytrace.h"
#include "vulkan/shaders/vk_shader.h"
#include "vulkan/textures/vk_renderbuffers.h"
#include "vulkan/textures/vk_samplers.h"
#include "vulkan/textures/vk_hwtexture.h"
#include "vulkan/textures/vk_texture.h"
#include "vulkan/textures/vk_framebuffer.h"
#include <zvulkan/vulkanswapchain.h>
#include <zvulkan/vulkanbuilders.h>
#include <zvulkan/vulkansurface.h>
#include <zvulkan/vulkancompatibledevice.h>
#include "vulkan/system/vk_commandbuffer.h"
#include "vulkan/system/vk_buffer.h"
#include "engineerrors.h"
#include "c_dispatch.h"
#include "texturemanager.h"

FString JitCaptureStackTrace(int framesToSkip, bool includeNativeFrames, int maxFrames = -1);

EXTERN_CVAR(Int, gl_tonemap)
EXTERN_CVAR(Int, screenblocks)
EXTERN_CVAR(Bool, cl_capfps)

CVAR(Bool, vk_raytrace, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

// Physical device info
static std::vector<VulkanCompatibleDevice> SupportedDevices;
int vkversion;

CUSTOM_CVAR(Bool, vk_debug, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	Printf("This won't take effect until " GAMENAME " is restarted.\n");
}

CVAR(Bool, vk_debug_callstack, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

CUSTOM_CVAR(Int, vk_device, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	Printf("This won't take effect until " GAMENAME " is restarted.\n");
}

CCMD(vk_listdevices)
{
	for (size_t i = 0; i < SupportedDevices.size(); i++)
	{
		Printf("#%d - %s\n", (int)i, SupportedDevices[i].Device->Properties.Properties.deviceName);
	}
}

void VulkanError(const char* text)
{
	throw CVulkanError(text);
}

void VulkanPrintLog(const char* typestr, const std::string& msg)
{
	bool showcallstack = strstr(typestr, "error") != nullptr;

	if (showcallstack)
		Printf("\n");

	Printf(TEXTCOLOR_RED "[%s] ", typestr);
	Printf(TEXTCOLOR_WHITE "%s\n", msg.c_str());

	if (vk_debug_callstack && showcallstack)
	{
		FString callstack = JitCaptureStackTrace(0, true, 5);
		if (!callstack.IsEmpty())
			Printf("%s\n", callstack.GetChars());
	}
}

VulkanRenderDevice::VulkanRenderDevice(void *hMonitor, bool fullscreen, std::shared_ptr<VulkanSurface> surface) :
	Super(hMonitor, fullscreen)
{
	VulkanDeviceBuilder builder;
	builder.OptionalRayQuery();
	builder.OptionalExtension("VK_KHR_external_memory");
	builder.OptionalExtension("VK_KHR_external_memory_win32");
	builder.OptionalExtension("VK_KHR_external_semaphore");
	builder.OptionalExtension("VK_KHR_external_semaphore_win32");
	builder.OptionalExtension("VK_KHR_timeline_semaphore");
	builder.Surface(surface);
	builder.SelectDevice(vk_device);
	SupportedDevices = builder.FindDevices(surface->Instance);
	device = builder.Create(surface->Instance);
}

// peer/offscreen constructor - no window, no swapchain. for the dual-GPU bridge's second
// device (see compositor/): it never presents anything itself, so there's no surface to
// query presentation support against, and no window for the Super() base to touch (the
// no-arg SystemBaseFrameBuffer constructor, added specifically for this). reuses the
// *same* VulkanInstance the primary device already created rather than standing up a
// redundant second one - one VkInstance, two VkDevices under it.
//
// physicalDeviceIndex indexes into *this builder's own* FindDevices() result (no surface,
// so no swapchain requirement) - not the raw vkEnumeratePhysicalDevices order, and not the
// primary's own filtered list either (that one requires swapchain support via .Surface()).
// FindPeerDeviceIndex() below builds the matching candidate list before picking an index,
// so the two stay in the same space.
VulkanRenderDevice::VulkanRenderDevice(std::shared_ptr<VulkanInstance> instance, int physicalDeviceIndex) :
	Super()
{
	mIsPeerDevice = true;

	VulkanDeviceBuilder builder;
	builder.OptionalRayQuery();
	builder.OptionalExtension("VK_KHR_external_memory");
	builder.OptionalExtension("VK_KHR_external_memory_win32");
	builder.OptionalExtension("VK_KHR_external_semaphore");
	builder.OptionalExtension("VK_KHR_external_semaphore_win32");
	builder.OptionalExtension("VK_KHR_timeline_semaphore");
	builder.SelectDevice(physicalDeviceIndex);
	// deliberately not touching the SupportedDevices global here - that one drives
	// vk_listdevices/vk_device for the *primary*, and this constructor's FindDevices()
	// result (no surface requirement) isn't the same list the primary is showing the user.
	device = builder.Create(instance);
}

// finds the physical device index a peer constructor should use: the first device in the
// no-surface candidate list that isn't the one `existing` (the primary) is already running
// on. returns -1 if there isn't a second usable device.
static int FindPeerDeviceIndex(std::shared_ptr<VulkanInstance> instance, VulkanDevice *existing)
{
	VulkanDeviceBuilder finder;
	finder.OptionalRayQuery();
	auto candidates = finder.FindDevices(instance);
	for (size_t i = 0; i < candidates.size(); i++)
	{
		if (candidates[i].Device->Device != existing->PhysicalDevice.Device)
			return (int)i;
	}
	return -1;
}

VulkanRenderDevice::~VulkanRenderDevice()
{
	// tear the peer down first, while the primary (and the shared VulkanInstance) is still
	// in a fully known-good state. mPeerDevice is always null on a peer itself.
	if (mPeerDevice) ShutdownPeerHandoff();
	mPeerDevice.reset();

	// the OpenXR session is tied to the *primary* device - a peer tearing down must never
	// touch it, or it'd yank the headset out from under whatever's still using the primary.
	if (!mIsPeerDevice)
		DGpuOpenXRSession::Get().Shutdown(); // while the device backing it is still fully alive

	device->vk.vkDeviceWaitIdle(device->device); // make sure the GPU is no longer using any objects before RAII tears them down

	delete mVertexData;
	delete mSkyData;
	delete mViewpoints;
	delete mLights;
	delete mBones;
	mShadowMap.Reset();

	if (mDescriptorSetManager)
	{
		if (mIsPeerDevice)
			mDescriptorSetManager->DeleteMaterials();
		mDescriptorSetManager->Deinit();
	}
	if (mTextureManager)
		mTextureManager->Deinit();
	if (mBufferManager)
		mBufferManager->Deinit();
	if (mShaderManager)
		mShaderManager->Deinit();

	if (mCommands)
		mCommands->DeleteFrameObjects();
}

static VulkanRenderDevice::EyeCaps CommonEyeCaps(VulkanDevice *a, VulkanDevice *b)
{
	VulkanRenderDevice::EyeCaps caps;
	const auto &x = a->EnabledFeatures.Features;
	const auto &y = b->EnabledFeatures.Features;
	caps.clip = x.shaderClipDistance && y.shaderClipDistance;
	caps.clampDepth = x.depthClamp && y.depthClamp;
	if (x.samplerAnisotropy && y.samplerAnisotropy)
		caps.anisotropy = min(a->PhysicalDevice.Properties.Properties.limits.maxSamplerAnisotropy,
			b->PhysicalDevice.Properties.Properties.limits.maxSamplerAnisotropy);

	auto counts = [&](VkFormat format, VkImageUsageFlags usage) -> VkSampleCountFlags {
		VkSampleCountFlags mask = ~0u;
		for (auto dev : { a, b })
		{
			VkImageFormatProperties props{};
			if (vkGetPhysicalDeviceImageFormatProperties(dev->PhysicalDevice.Device, format, VK_IMAGE_TYPE_2D,
				VK_IMAGE_TILING_OPTIMAL, usage | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &props) != VK_SUCCESS)
				return 0;
			const auto &l = dev->PhysicalDevice.Properties.Properties.limits;
			mask &= props.sampleCounts & l.sampledImageColorSampleCounts & l.sampledImageDepthSampleCounts &
				l.sampledImageStencilSampleCounts & l.framebufferColorSampleCounts & l.framebufferDepthSampleCounts & l.framebufferStencilSampleCounts;
		}
		return mask;
	};
	const auto color = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	const auto depth = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	if (!counts(caps.depth, depth)) caps.depth = VK_FORMAT_D32_SFLOAT_S8_UINT;
	if (!counts(caps.normal, color)) caps.normal = VK_FORMAT_R8G8B8A8_UNORM;
	caps.samples = counts(caps.depth, depth) & counts(caps.normal, color) & counts(VK_FORMAT_R8G8B8A8_UNORM, color) &
		counts(VK_FORMAT_R16G16B16A16_SFLOAT, color | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
	// The remaining pipeline, SSAO, palette and exposure targets are single-sample.
	const auto transfer = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	if (!(caps.samples & counts(VK_FORMAT_R32_SFLOAT, color | transfer) &
		counts(VK_FORMAT_R16G16B16A16_SFLOAT, color | transfer) &
		counts(VK_FORMAT_R16G16_SFLOAT, color) &
		counts(VK_FORMAT_R16G16B16A16_SNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT) &
		counts(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT) & VK_SAMPLE_COUNT_1_BIT))
		throw std::runtime_error("no common scene/exposure formats");
	return caps;
}

void VulkanRenderDevice::InitializeState()
{
	static bool first = true;
	if (first)
	{
		PrintStartupLog();
		first = false;
	}

	// Use the same names here as OpenGL returns.
	switch (device->PhysicalDevice.Properties.Properties.vendorID)
	{
	case 0x1002: vendorstring = "ATI Technologies Inc.";     break;
	case 0x10DE: vendorstring = "NVIDIA Corporation";  break;
	case 0x8086: vendorstring = "Intel";   break;
	default:     vendorstring = "Unknown"; break;
	}

	hwcaps = RFL_SHADER_STORAGE_BUFFER | RFL_BUFFER_STORAGE;
	glslversion = 4.50f;
	uniformblockalignment = (unsigned int)device->PhysicalDevice.Properties.Properties.limits.minUniformBufferOffsetAlignment;
	maxuniformblock = device->PhysicalDevice.Properties.Properties.limits.maxUniformBufferRange;

	// dual-GPU bridge: if this machine has a second usable Vulkan device, stand up a peer
	// for it now so texture/buffer duplication has somewhere to duplicate to later. safe to
	// keep alive for the whole session now that ZVulkan uses a per-device dispatch table
	// (see docs/milestones.md - a second VkDevice used to silently corrupt the primary's
	// own Vulkan calls via volk's old global-only dispatch). never fatal if this fails - a
	// peer is an optimization for stereo rendering, not something startup should die over.
	if (!mIsPeerDevice)
	{
		auto logLuid = [](VulkanDevice *dev) {
			VkPhysicalDeviceIDProperties id{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
			VkPhysicalDeviceProperties2 props{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id };
			vkGetPhysicalDeviceProperties2(dev->PhysicalDevice.Device, &props);
			if (id.deviceLUIDValid)
			{
				unsigned parts[2];
				memcpy(parts, id.deviceLUID, sizeof(parts));
				Printf("dual-GPU: device %s luid 0x%08X_0x%08X\n", props.properties.deviceName, parts[1], parts[0]);
			}
		};
		logLuid(device.get());
		// ray-traced lighting changes shader and descriptor layouts at startup and only the primary
		// builds acceleration structures, so a peer would force it off for everyone. Players who turned
		// it on keep it; the split eye just isn't available until it's off again.
		int peerIndex = vk_raytrace ? -1 : FindPeerDeviceIndex(device->Instance, device.get());
		if (vk_raytrace) Printf("dual-GPU: no peer device while vk_raytrace is on\n");
		if (peerIndex >= 0)
		{
			try
			{
				auto peer = std::make_unique<VulkanRenderDevice>(device->Instance, peerIndex);
				peer->eyeCaps = CommonEyeCaps(device.get(), peer->device.get());
				// Stream buffers use screen's stride, even on the peer.
				const auto &limits = peer->device->PhysicalDevice.Properties.Properties.limits;
				peer->uniformblockalignment = uniformblockalignment = max((unsigned)uniformblockalignment, (unsigned)limits.minUniformBufferOffsetAlignment);
				peer->maxuniformblock = maxuniformblock = min((unsigned)maxuniformblock, limits.maxUniformBufferRange);
				peer->InitializePeerResources();
				eyeCaps = peer->eyeCaps;
				Printf("dual-GPU: common aniso<=%.1f MSAA mask=%#x depth=%d normal=%d clip=%d depthClamp=%d SSBO=on raytrace=off (query=%d/%d) shadowmap=off while the split eye is on (primary-only resources)\n",
					eyeCaps.anisotropy, eyeCaps.samples, eyeCaps.depth, eyeCaps.normal, eyeCaps.clip, eyeCaps.clampDepth,
					device->SupportsExtension(VK_KHR_RAY_QUERY_EXTENSION_NAME), peer->device->SupportsExtension(VK_KHR_RAY_QUERY_EXTENSION_NAME));
				logLuid(peer->device.get());
				Printf("dual-GPU: peer device ready (%s)\n", peer->DeviceName());
				mPeerDevice = std::move(peer);
			}
			catch (const std::exception& e)
			{
				uniformblockalignment = (unsigned)device->PhysicalDevice.Properties.Properties.limits.minUniformBufferOffsetAlignment;
				maxuniformblock = device->PhysicalDevice.Properties.Properties.limits.maxUniformBufferRange;
				eyeCaps = {};
				Printf(TEXTCOLOR_YELLOW "dual-GPU: peer device init failed (%s) - continuing single-GPU\n", e.what());
			}
		}
	}

	mCommands.reset(new VkCommandBufferManager(this));

	mSamplerManager.reset(new VkSamplerManager(this));
	mTextureManager.reset(new VkTextureManager(this));
	mFramebufferManager.reset(new VkFramebufferManager(this));
	mBufferManager.reset(new VkBufferManager(this));
	mBufferManager->Init();

	mScreenBuffers.reset(new VkRenderBuffers(this));
	mSaveBuffers.reset(new VkRenderBuffers(this));
	mActiveRenderBuffers = mScreenBuffers.get();

	mPostprocess.reset(new VkPostprocess(this));
	mDescriptorSetManager.reset(new VkDescriptorSetManager(this));
	mRenderPassManager.reset(new VkRenderPassManager(this));
	mRaytrace.reset(new VkRaytrace(this));

	mVertexData = new FFlatVertexBuffer(this, GetWidth(), GetHeight());
	mSkyData = new FSkyVertexBuffer;
	mViewpoints = new HWViewpointBuffer(this);
	mLights = new FLightBuffer(this);
	mBones = new BoneBuffer(this);

	mShaderManager.reset(new VkShaderManager(this));
	mDescriptorSetManager->Init();
#ifdef __APPLE__
	mRenderState.reset(new VkRenderStateMolten(this));
#else
	mRenderState.reset(new VkRenderState(this));
#endif
}

// Offscreen scene and post-processing resources. Only the primary presents.
void VulkanRenderDevice::InitializePeerResources()
{
	switch (device->PhysicalDevice.Properties.Properties.vendorID)
	{
	case 0x1002: vendorstring = "ATI Technologies Inc.";     break;
	case 0x10DE: vendorstring = "NVIDIA Corporation";  break;
	case 0x8086: vendorstring = "Intel";   break;
	default:     vendorstring = "Unknown"; break;
	}

	hwcaps = RFL_SHADER_STORAGE_BUFFER | RFL_BUFFER_STORAGE;
	glslversion = 4.50f;

	mCommands.reset(new VkCommandBufferManager(this));
	mSamplerManager.reset(new VkSamplerManager(this));
	mTextureManager.reset(new VkTextureManager(this));
	mBufferManager.reset(new VkBufferManager(this));
	mBufferManager->Init();

	// these three used to be screen-> only (no device parameter at all) - fixed so each
	// device can have its own. needed here because VkDescriptorSetManager::Init() below
	// binds them by name (ViewpointUBO/LightBufferSSO/BoneBufferSSO) straight out of this
	// device's own VkBufferManager.
	mViewpoints = new HWViewpointBuffer(this);
	mLights = new FLightBuffer(this);
	mBones = new BoneBuffer(this);

	mDescriptorSetManager.reset(new VkDescriptorSetManager(this));
	mDescriptorSetManager->Init();

	mRenderPassManager.reset(new VkRenderPassManager(this));
	mPostprocess.reset(new VkPostprocess(this));

	// same "used to be screen-> only, fixed" story as the three buffers above. must come
	// after mRenderPassManager - SetFormat() below calls fb->GetRenderPassManager().
	mVertexData = new FFlatVertexBuffer(this, 1, 1);
	mSkyData = new FSkyVertexBuffer(this);

	// constructed but not BeginFrame()'d yet - that allocates the scene color/depth images
	// and needs the per-eye size, which only exists once an OpenXR session has started (see
	// SetPeerEyeRenderSize, called from UpdateOpenXRLifecycle). safe to construct either
	// way: the ctor is a no-op until BeginFrame() is called.
	mScreenBuffers.reset(new VkRenderBuffers(this));
	mActiveRenderBuffers = mScreenBuffers.get();

	mRenderState.reset(new VkRenderState(this));

	// the primary gets its shaders compiled incrementally across startup frames (see the
	// screen->CompileNextShader() loop in d_main.cpp) so a progress screen can update in
	// between calls - nothing like that exists for the peer, and nothing needs it to, so
	// just run the whole thing to completion here. checked: this is already fully
	// self-contained per device (fb->device, fb->RaytracingEnabled()) with no screen->
	// references at all - the compilation itself needed no fixing, just a driver.
	mShaderManager.reset(new VkShaderManager(this));
	while (!mShaderManager->CompileNextShader()) {}
}

// decided: the peer renders one eye at the size the OpenXR runtime recommends for that eye
// (xrEnumerateViewConfigurationViews' recommendedImageRect), same as the primary's eye - no
// extra scale factor for now; the benchmark step will show whether the peer GPU keeps up.
// BeginFrame() records image layout barriers into the peer's own draw commands, and the
// peer has no frame loop of its own yet to submit them, so flush right away (finish=false:
// no swapchain acquire/present, which the peer doesn't have).
void VulkanRenderDevice::SetPeerEyeRenderSize(int width, int height)
{
	if (!mIsPeerDevice || width <= 0 || height <= 0)
		return;
	mCommands->WaitForCommands(false);
	mScreenBuffers->BeginFrame(width, height, width, height);
	mCommands->WaitForCommands(false);
	Printf("dual-GPU: peer render target %dx%d (one eye)\n", width, height);
}

static float HalfToFloat(uint16_t h)
{
	uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1f, mant = h & 0x3ff;
	float v;
	if (exp == 0) v = ldexpf((float)mant, -24);
	else if (exp == 31) v = mant ? NAN : INFINITY;
	else v = ldexpf((float)(mant | 0x400), (int)exp - 25);
	return sign ? -v : v;
}

// the first real draw on the peer: clear its eye render target to magenta, draw `tex` over
// the left half with a material the peer owns (its own VkMaterial, binding its own
// duplicated copy of the texture - not the primary's), then copy the middle row back to
// the CPU and check both halves. this is the one Apply() end to end that milestone step 3
// was building toward: pipeline from the peer's compiled shaders, descriptor sets from the
// peer's managers, vertices from the peer's own FFlatVertexBuffer, all on the second GPU.
// returns true if the drawn half came back as something other than the clear color and
// the undrawn half came back as the clear color.
bool VulkanRenderDevice::DrawPeerTestQuad(FGameTexture *tex, int clampmode)
{
	if (!mIsPeerDevice || !tex)
		return false;
	int w = mScreenBuffers->GetWidth(), h = mScreenBuffers->GetHeight();
	if (w <= 0 || h <= 0)
	{
		Printf("dual-GPU: peer render target not allocated yet\n");
		return false;
	}

	mCommands->WaitForCommands(false);
	// a mini version of the primary's BeginFrame(), just the per-frame resets this draw uses
	mViewpoints->Clear();
	mCommands->BeginFrame();
	mTextureManager->BeginFrame();
	mRenderState->BeginFrame();
	mDescriptorSetManager->BeginFrame();

	mSceneClearColor[0] = 1.0f; mSceneClearColor[1] = 0.0f; mSceneClearColor[2] = 1.0f; mSceneClearColor[3] = 1.0f;

	VkImageTransition()
		.AddImage(&mScreenBuffers->SceneColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false)
		.Execute(mCommands->GetDrawCommands());
	SetSceneRenderTarget(false);

	auto &rs = *mRenderState;
	rs.SetViewport(0, 0, w, h);
	rs.SetScissor(-1, -1, -1, -1);
	mViewpoints->Set2D(rs, w, h);
	rs.EnableDepthTest(false);
	rs.EnableStencil(false);
	rs.Clear(CT_Color);
	rs.SetVertexBuffer(mVertexData);
	rs.SetRenderStyle(STYLE_Normal);
	rs.SetTextureMode(TM_NORMAL);
	rs.EnableTexture(true);
	rs.EnableFog(false);
	rs.SetSoftLightLevel(255);
	rs.SetColor(1, 1, 1, 1);
	rs.AlphaFunc(Alpha_GEqual, 0.f);
	// the ordinary texture path: this render state belongs to the peer, so it resolves the
	// peer's own material for the texture (FGameTexture::PeerMaterial), creating it on first use
	rs.SetMaterial(tex, UF_None, 0, clampmode, 0, -1);

	auto verts = mVertexData->AllocVertices(4);
	float half = (float)(w / 2);
	verts.first[0].Set(0, 0, 0, 0, 0);
	verts.first[1].Set(0, (float)h, 0, 0, 1);
	verts.first[2].Set(half, 0, 0, 1, 0);
	verts.first[3].Set(half, (float)h, 0, 1, 1);
	rs.Draw(DT_TriangleStrip, verts.second, 4);
	rs.EndRenderPass();

	bool canRead = mScreenBuffers->GetSceneSamples() == VK_SAMPLE_COUNT_1_BIT;
	std::unique_ptr<VulkanBuffer> staging;
	if (canRead)
	{
		VkImageTransition()
			.AddImage(&mScreenBuffers->SceneColor, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false)
			.Execute(mCommands->GetDrawCommands());
		staging = BufferBuilder()
			.Size(w * 8)
			.Usage(VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_TO_CPU)
			.DebugName("DrawPeerTestQuad")
			.Create(device.get());
		VkBufferImageCopy region = {};
		region.imageOffset.y = h / 2;
		region.imageExtent.width = w;
		region.imageExtent.height = 1;
		region.imageExtent.depth = 1;
		region.imageSubresource.layerCount = 1;
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		mCommands->GetDrawCommands()->copyImageToBuffer(mScreenBuffers->SceneColor.Image->image, mScreenBuffers->SceneColor.Layout, staging->buffer, 1, &region);
		VkImageTransition()
			.AddImage(&mScreenBuffers->SceneColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false)
			.Execute(mCommands->GetDrawCommands());
	}

	mRenderState->EndFrame();
	mCommands->WaitForCommands(false);

	if (!canRead)
	{
		Printf("dual-GPU: peer draw submitted, but the scene target is multisampled so it can't be read back directly (set gl_multisample 1 to check pixels)\n");
		return true;
	}

	uint16_t *row = (uint16_t*)staging->Map(0, w * 8);
	auto px = [&](int x, float out[4]) { for (int c = 0; c < 4; c++) out[c] = HalfToFloat(row[x * 4 + c]); };
	float drawn[4], cleared[4];
	px(w / 4, drawn);
	px(w * 3 / 4, cleared);
	staging->Unmap();

	auto isMagenta = [](const float c[4]) { return fabsf(c[0] - 1) < 0.01f && fabsf(c[1]) < 0.01f && fabsf(c[2] - 1) < 0.01f; };
	bool ok = !isMagenta(drawn) && isMagenta(cleared);
	Printf("dual-GPU: peer draw %s - drawn half (%.3f %.3f %.3f %.3f), cleared half (%.3f %.3f %.3f %.3f)\n",
		ok ? "OK" : "FAILED", drawn[0], drawn[1], drawn[2], drawn[3], cleared[0], cleared[1], cleared[2], cleared[3]);
	return ok;
}

// The primary's 2D layer for this frame (console, menus, HUD, intermission screens -
// whatever twod holds) drawn again on the peer through the stock ::Draw2D, so every texture
// it uses goes through the peer's own material lookup rather than one hand-picked texture.
// Shape2D commands (automap fills and the like) are skipped on the peer - see ::Draw2D. The
// result is written to a PNG instead of checked in code: there's no reference image on the
// peer to compare against, and a picture of the frame is the real test anyway.
bool VulkanRenderDevice::DrawPeer2D(F2DDrawer *drawer, const char *pngPath)
{
	if (!mIsPeerDevice || !drawer)
		return false;
	int w = mScreenBuffers->GetWidth(), h = mScreenBuffers->GetHeight();
	if (w <= 0 || h <= 0)
	{
		Printf("dual-GPU: peer render target not allocated yet\n");
		return false;
	}
	if (mScreenBuffers->GetSceneSamples() != VK_SAMPLE_COUNT_1_BIT)
	{
		Printf("dual-GPU: peer scene target is multisampled, can't read it back (set gl_multisample 1)\n");
		return false;
	}

	mCommands->WaitForCommands(false);
	// ::Draw2D maps scissor rects through ScreenToWindowX/Y, so the peer needs its own idea of
	// "the screen": the whole eye target, with the drawer's virtual size as the game size.
	mScreenViewport = { 0, 0, w, h };
	mGameScreenWidth = drawer->GetWidth();
	mGameScreenHeight = drawer->GetHeight();

	mViewpoints->Clear();
	mCommands->BeginFrame();
	mTextureManager->BeginFrame();
	mRenderState->BeginFrame();
	mDescriptorSetManager->BeginFrame();

	// magenta background, cleared outside the render pass: a render-state Clear(CT_Color)
	// wouldn't survive, since ::Draw2D's own Clear(CT_Stencil) replaces pending clears
	VkImageTransition()
		.AddImage(&mScreenBuffers->SceneColor, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false)
		.Execute(mCommands->GetDrawCommands());
	VkClearColorValue magenta = { { 1.0f, 0.0f, 1.0f, 1.0f } };
	VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	mCommands->GetDrawCommands()->clearColorImage(mScreenBuffers->SceneColor.Image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &magenta, 1, &range);
	VkImageTransition()
		.AddImage(&mScreenBuffers->SceneColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false)
		.Execute(mCommands->GetDrawCommands());
	SetSceneRenderTarget(false);
	mRenderState->SetScissor(-1, -1, -1, -1);

	::Draw2D(drawer, *mRenderState, 0, 0, w, h, this);
	mRenderState->EndRenderPass();

	double covered = 0;
	bool saved = WriteSceneTargetToPNG(pngPath, &covered);
	Printf("dual-GPU: peer 2D pass drew %u commands, covered %.1f%% of the %dx%d target, %u peer materials; %s %s\n",
		drawer->mData.Size(), 100.0 * covered, w, h, (unsigned)mDescriptorSetManager->MaterialCount(),
		saved ? "wrote" : "FAILED to write", pngPath);
	return saved;
}

// Ends the peer's frame (after its render pass is closed), copies the whole eye target back
// and writes it as an 8-bit PNG. `covered` gets the fraction of pixels that aren't the
// magenta clear colour. Used by the 2D and 3D replays.
bool VulkanRenderDevice::WriteSceneTargetToPNG(const char *pngPath, double *covered)
{
	int w = mScreenBuffers->GetWidth(), h = mScreenBuffers->GetHeight();
	VkImageTransition()
		.AddImage(&mScreenBuffers->SceneColor, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, false)
		.Execute(mCommands->GetDrawCommands());
	auto staging = BufferBuilder()
		.Size((size_t)w * h * 8)
		.Usage(VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_TO_CPU)
		.DebugName("WriteSceneTargetToPNG")
		.Create(device.get());
	VkBufferImageCopy region = {};
	region.imageExtent.width = w;
	region.imageExtent.height = h;
	region.imageExtent.depth = 1;
	region.imageSubresource.layerCount = 1;
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	mCommands->GetDrawCommands()->copyImageToBuffer(mScreenBuffers->SceneColor.Image->image, mScreenBuffers->SceneColor.Layout, staging->buffer, 1, &region);
	VkImageTransition()
		.AddImage(&mScreenBuffers->SceneColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false)
		.Execute(mCommands->GetDrawCommands());

	mRenderState->EndFrame();
	mCommands->WaitForCommands(false);

	// rgba16f -> rgb8. the scene target is stored bottom row first (the present pass flips
	// it), so flip here too.
	std::vector<uint8_t> rgb((size_t)w * h * 3);
	const uint16_t *src = (const uint16_t*)staging->Map(0, (size_t)w * h * 8);
	size_t n = 0;
	for (size_t i = 0; i < (size_t)w * h; i++)
	{
		float c[3];
		size_t out = ((size_t)(h - 1 - i / w) * w + i % w) * 3;
		for (int k = 0; k < 3; k++)
		{
			c[k] = HalfToFloat(src[i * 4 + k]);
			rgb[out + k] = (uint8_t)clamp(c[k] * 255.0f + 0.5f, 0.0f, 255.0f);
		}
		if (!(fabsf(c[0] - 1) < 0.01f && fabsf(c[1]) < 0.01f && fabsf(c[2] - 1) < 0.01f))
			n++;
	}
	staging->Unmap();
	if (covered) *covered = (double)n / ((double)w * h);

	std::unique_ptr<FileWriter> file(FileWriter::Open(pngPath));
	return file && M_CreatePNG(file.get(), rgb.data(), nullptr, SS_RGB, w, h, w * 3, 1.0f) && M_FinishPNG(file.get());
}

DFrameBuffer *VulkanRenderDevice::GetPeerFrameBuffer()
{
	return vr_mode == VR_OPENXR && DGpuOpenXRSession::Get().WrongAdapter() ? nullptr : mPeerDevice.get();
}

// Mirror the primary's buffers so the split eye's draw lists and portal lines
// retain valid indices. Nested scenes allocate past the mirrored range.
// Debug captures clear to magenta to expose any gaps in scene coverage.
bool VulkanRenderDevice::BeginPeerSceneReplay(DFrameBuffer *from)
{
	if (!mIsPeerDevice || !from)
		return false;
	// wait before reusing mapped buffers, leaving the primary free after submission
	mCommands->WaitForCommands(false);
	if (from->mPeerSceneRequest.IsEmpty() &&
		(mScreenBuffers->GetWidth() != from->mScreenViewport.width || mScreenBuffers->GetHeight() != from->mScreenViewport.height))
		SetPeerEyeRenderSize(from->mScreenViewport.width, from->mScreenViewport.height);
	int w = mScreenBuffers->GetWidth(), h = mScreenBuffers->GetHeight();
	if (w <= 0 || h <= 0)
	{
		Printf("dual-GPU: peer render target not allocated yet\n");
		return false;
	}
	if (from->mPeerSceneRequest.IsNotEmpty() && mScreenBuffers->GetSceneSamples() != VK_SAMPLE_COUNT_1_BIT)
	{
		Printf("dual-GPU: peer scene target is multisampled, can't read it back (set gl_multisample 1)\n");
		return false;
	}

	auto start = std::chrono::steady_clock::now();
	mVertexData->MirrorFrom(*from->mVertexData);
	if (!mLights->MirrorFrom(*from->mLights) || !mBones->MirrorFrom(*from->mBones))
	{
		Printf("dual-GPU: light/bone buffers aren't storage buffers on both devices, can't mirror them\n");
		return false;
	}

	mScreenViewport = { 0, 0, w, h };
	mSceneViewport = { 0, 0, w, h };
	if (w == from->mScreenViewport.width && h == from->mScreenViewport.height)
	{
		mSceneViewport = from->mSceneViewport;
		mScreenBuffers->BeginFrame(w, h, mSceneViewport.width, mSceneViewport.height);
	}
	peerMirrorMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	mViewpoints->Clear();
	mCommands->BeginFrame();
	if (VRSceneTimingEnabled()) BeginSceneTiming();
	mTextureManager->BeginFrame();
	mRenderState->BeginFrame();
	mDescriptorSetManager->BeginFrame();

	// debug captures clear to magenta so coverage gaps show; the real split eye uses the
	// primary's clear colour, so areas outside the 3D view (status bar strip) match it
	if (from->mPeerSceneRequest.IsNotEmpty())
	{
		mSceneClearColor[0] = 1.0f; mSceneClearColor[1] = 0.0f; mSceneClearColor[2] = 1.0f; mSceneClearColor[3] = 1.0f;
	}
	else
		memcpy(mSceneClearColor, from->mSceneClearColor, sizeof(mSceneClearColor));
	ImageTransitionScene(false);
	auto pass = from->RenderState()->GetPassType();
	SetSceneRenderTarget(pass == GBUFFER_PASS);

	auto &rs = *mRenderState;
	// a fresh render state leaves the texture mode at -1 (unset), and walls and flats never
	// set it themselves - the primary's state already holds TM_NORMAL from earlier in its
	// frame. as a raw -1 every TEXF_* bit is on in the shader, so the placeholder detail
	// layer multiplied every wall and flat to black.
	rs.SetTextureMode(TM_NORMAL);
	rs.SetPassType(pass);
	rs.EnableDrawBuffers(rs.GetPassDrawBufferCount(), true);
	rs.SetVertexBuffer(mVertexData);
	rs.SetScissor(0, 0, -1, -1);
	rs.Clear(CT_Color | CT_Depth | CT_Stencil);
	rs.SetViewport(mSceneViewport.left, mSceneViewport.top, mSceneViewport.width, mSceneViewport.height);
	rs.SetScissor(mSceneViewport.left, mSceneViewport.top, mSceneViewport.width, mSceneViewport.height);
	rs.EnableMultisampling(true);
	rs.EnableDepthTest(true);
	rs.EnableStencil(true);
	rs.SetStencil(0, SOP_Keep, SF_AllOn);
	return true;
}

bool VulkanRenderDevice::EndPeerSceneReplay(const char *pngPath)
{
	if (!mIsPeerDevice)
		return false;
	mRenderState->EndRenderPass();
	if (!pngPath)
	{
		mRenderState->EndFrame();
		mCommands->FlushCommands(false, true);
		return true;
	}
	double covered = 0;
	bool saved = WriteSceneTargetToPNG(pngPath, &covered);
	Printf("dual-GPU: peer 3D replay covered %.1f%% of the %dx%d target, %u peer materials, %u vertices mirrored; %s %s\n",
		100.0 * covered, mScreenBuffers->GetWidth(), mScreenBuffers->GetHeight(), (unsigned)mDescriptorSetManager->MaterialCount(),
		(unsigned)mVertexData->mCurIndex, saved ? "wrote" : "FAILED to write", pngPath);
	return saved;
}

// vr_peer_draw3d [file.png] [width] [height]: the next main view replays its (last) eye's
// scene on the peer and writes the peer's eye target. with a size, the target is
// (re)allocated at that size first - use the window's size to compare against a screenshot
// with the same aspect ratio. otherwise 512x512 if nothing allocated it yet.
CCMD(vr_peer_draw3d)
{
	auto fb = dynamic_cast<VulkanRenderDevice*>(screen);
	auto peer = fb ? fb->GetPeerDevice() : nullptr;
	if (!peer)
	{
		Printf("dual-GPU: no peer device (single GPU, or the peer failed to build)\n");
		return;
	}
	if (argv.argc() > 2)
	{
		int width = atoi(argv[2]);
		int height = argv.argc() > 3 ? atoi(argv[3]) : width;
		peer->SetPeerEyeRenderSize(width, height);
	}
	else if (peer->GetBuffers()->GetWidth() <= 0)
		peer->SetPeerEyeRenderSize(512, 512);
	fb->mPeerSceneRequest = argv.argc() > 1 ? argv[1] : "peer3d.png";
}

// vr_peer_draw2d [file.png] [size]: at the end of the next frame, re-renders that frame's 2D
// layer on the peer (DrawPeer2D) and writes what came out. same eye-target allocation as
// vr_peer_drawtest.
CCMD(vr_peer_draw2d)
{
	auto fb = dynamic_cast<VulkanRenderDevice*>(screen);
	auto peer = fb ? fb->GetPeerDevice() : nullptr;
	if (!peer)
	{
		Printf("dual-GPU: no peer device (single GPU, or the peer failed to build)\n");
		return;
	}
	if (peer->GetBuffers()->GetWidth() <= 0)
	{
		int size = argv.argc() > 2 ? atoi(argv[2]) : 512;
		peer->SetPeerEyeRenderSize(size, size);
	}
	fb->mPeer2DRequest = argv.argc() > 1 ? argv[1] : "peer2d.png";
}

// vr_peer_drawtest [texture] [size] [clampmode]: runs DrawPeerTestQuad on the peer (clampmode
// is a CLAMP_* value, default CLAMP_XY_NOMIP). without an OpenXR
// session (no headset) the peer's eye target isn't allocated, so it allocates one at
// `size` x `size` (default 512) first.
CCMD(vr_peer_drawtest)
{
	auto fb = dynamic_cast<VulkanRenderDevice*>(screen);
	auto peer = fb ? fb->GetPeerDevice() : nullptr;
	if (!peer)
	{
		Printf("dual-GPU: no peer device (single GPU, or the peer failed to build)\n");
		return;
	}
	const char *name = argv.argc() > 1 ? argv[1] : "TITLEPIC";
	FTextureID id = TexMan.CheckForTexture(name, ETextureType::Any);
	FGameTexture *tex = id.isValid() ? TexMan.GetGameTexture(id) : nullptr;
	if (!tex)
	{
		Printf("dual-GPU: no texture named %s\n", name);
		return;
	}
	if (peer->GetBuffers()->GetWidth() <= 0)
	{
		int size = argv.argc() > 2 ? atoi(argv[2]) : 512;
		peer->SetPeerEyeRenderSize(size, size);
	}
	peer->DrawPeerTestQuad(tex, argv.argc() > 3 ? atoi(argv[3]) : CLAMP_XY_NOMIP);
}

static void UpdateOpenXRLifecycle(VulkanRenderDevice *device)
{
	// tracks vr_mode across frames so this only fires on the actual transition, not every
	// frame - Init() isn't free to fail (creates+destroys an XrInstance) and calling it
	// every frame with no runtime installed would be pure waste.
	static bool wasOpenXR = false;
	static auto retry = std::chrono::steady_clock::time_point{};
	bool isOpenXR = (vr_mode == VR_OPENXR);

	auto &xr = DGpuOpenXRSession::Get();
	auto now = std::chrono::steady_clock::now();
	bool reconnect = xr.NeedsRestart() || retry != std::chrono::steady_clock::time_point{};
	if (isOpenXR && (!wasOpenXR || (reconnect && now >= retry)))
	{
		int eyeWidth = 0, eyeHeight = 0;
		// failure is fine, IsActive() just stays false
		bool ready = xr.Init(device, [](const char *s) { Printf("[dgpu-openxr] %s\n", s); });
		retry = {};
		if (!ready && reconnect && !xr.WrongAdapter()) retry = now + std::chrono::seconds(5);
		if (ready && device->GetPeerDevice() && xr.GetEyeRenderSize(eyeWidth, eyeHeight))
			device->GetPeerDevice()->SetPeerEyeRenderSize(eyeWidth, eyeHeight);
	}
	else if (!isOpenXR && wasOpenXR)
	{
		retry = {};
		xr.Shutdown();
	}

	if (isOpenXR) xr.SetRefresh(vr_xr_refresh);
	wasOpenXR = isOpenXR;
}

void VulkanRenderDevice::Update()
{

	twoD.Reset();
	Flush3D.Reset();

	Flush3D.Clock();

	GetPostprocess()->SetActiveRenderTarget();

	Draw2D();
	if (mPeerDevice && mPeer2DRequest.IsNotEmpty())
	{
		// after the primary's own pass (it does the one-time vertex colour swap) and before
		// Clear() throws the commands away
		mPeerDevice->DrawPeer2D(twod, mPeer2DRequest.GetChars());
		mPeer2DRequest = "";
	}
	twod->Clear();

	mRenderState->EndRenderPass();
	mRenderState->EndFrame();

	Flush3D.Unclock();

	mCommands->WaitForCommands(true);
	if (exposurePending)
	{
		auto data = exposureReadback->Map(0, sizeof(float));
		if (data)
		{
			if (vmaInvalidateAllocation(device->allocator, exposureReadback->allocation, 0, VK_WHOLE_SIZE) == VK_SUCCESS)
				memcpy(&sharedExposure, data, sizeof(float));
			exposureReadback->Unmap();
		}
		mPeerDevice->sharedExposure = sharedExposure;
		exposurePending = false;
	}
	mCommands->UpdateGpuStats();

	UpdateOpenXRLifecycle(this);
	Super::Update();
}

bool VulkanRenderDevice::CompileNextShader()
{
	return mShaderManager->CompileNextShader();
}

void VulkanRenderDevice::RenderTextureView(FCanvasTexture* tex, std::function<void(IntRect &)> renderFunc)
{
	auto BaseLayer = static_cast<VkHardwareTexture*>(tex->GetHardwareTexture(0, 0));

	VkTextureImage *image = BaseLayer->GetImage(tex, 0, 0);
	VkTextureImage *depthStencil = BaseLayer->GetDepthStencil(tex);

	mRenderState->EndRenderPass();

	VkImageTransition()
		.AddImage(image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false)
		.Execute(mCommands->GetDrawCommands());

	mRenderState->SetRenderTarget(image, depthStencil->View.get(), image->Image->width, image->Image->height, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT);

	IntRect bounds;
	bounds.left = bounds.top = 0;
	bounds.width = min(tex->GetWidth(), image->Image->width);
	bounds.height = min(tex->GetHeight(), image->Image->height);

	renderFunc(bounds);

	mRenderState->EndRenderPass();

	VkImageTransition()
		.AddImage(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false)
		.Execute(mCommands->GetDrawCommands());

	mRenderState->SetRenderTarget(&GetBuffers()->SceneColor, GetBuffers()->SceneDepthStencil.View.get(), GetBuffers()->GetWidth(), GetBuffers()->GetHeight(), VK_FORMAT_R16G16B16A16_SFLOAT, GetBuffers()->GetSceneSamples());

	tex->SetUpdated(true);
}

void VulkanRenderDevice::PostProcessScene(bool swscene, int fixedcm, float flash, const std::function<void()> &afterBloomDrawEndScene2D)
{
	if (!swscene) mPostprocess->BlitSceneToPostprocess(); // Copy the resulting scene to the current post process texture
	mPostprocess->PostProcessScene(fixedcm, flash, afterBloomDrawEndScene2D);
}

const char* VulkanRenderDevice::DeviceName() const
{
	return device->PhysicalDevice.Properties.Properties.deviceName;
}

void VulkanRenderDevice::SetVSync(bool vsync)
{
	mVSync = vsync;
}

void VulkanRenderDevice::PrecacheMaterial(FMaterial *mat, int translation)
{
	if (mat->Source()->GetUseType() == ETextureType::SWCanvas) return;

	MaterialLayerInfo* layer;
	int device = GetDeviceIndex(); // this device's own copy - see VkMaterial::GetDescriptorSet()

	auto systex = static_cast<VkHardwareTexture*>(mat->GetLayer(0, translation, &layer, device));
	systex->GetImage(layer->layerTexture, translation, layer->scaleFlags);

	int numLayers = mat->NumLayers();
	for (int i = 1; i < numLayers; i++)
	{
		auto syslayer = static_cast<VkHardwareTexture*>(mat->GetLayer(i, 0, &layer, device));
		syslayer->GetImage(layer->layerTexture, 0, layer->scaleFlags);
	}
}

IHardwareTexture *VulkanRenderDevice::CreateHardwareTexture(int numchannels)
{
	return new VkHardwareTexture(this, numchannels);
}

FMaterial* VulkanRenderDevice::CreateMaterial(FGameTexture* tex, int scaleflags)
{
	return new VkMaterial(this, tex, scaleflags);
}

// dual-GPU bridge: called from FTexture::GetHardwareTexture() right after the primary
// (this) creates its own hardware texture for a translation/scaleflags combo it's never
// needed before. if a peer device exists, eagerly create and upload the same texture data
// on it too, into slot 1 of the same container - textures are static/read-mostly, so this
// duplicates the CPU-side upload rather than sharing GPU memory across devices (the latter
// is what the compositor's D3D12 bridge exists for, for the one thing that actually needs
// it: the finished rendered frame, not every texture the level uses).
void VulkanRenderDevice::DuplicateTextureToPeer(FTexture* tex, int translation, int scaleflags)
{
	auto peer = GetPeerDevice();
	if (!peer)
		return;

	if (tex->SystemTextures.GetHardwareTexture(translation, scaleflags, 1) != nullptr)
		return; // already duplicated

	bool indexed = scaleflags & CTF_Indexed;
	auto peerTex = static_cast<VkHardwareTexture*>(peer->CreateHardwareTexture(indexed ? 1 : 4));
	tex->SystemTextures.AddHardwareTexture(translation, scaleflags, peerTex, 1);
	peerTex->GetImage(tex, translation, scaleflags); // force the upload now rather than leaving it lazy - nothing will ever draw with the peer's copy to trigger it later
}

IVertexBuffer *VulkanRenderDevice::CreateVertexBuffer()
{
	return GetBufferManager()->CreateVertexBuffer();
}

IIndexBuffer *VulkanRenderDevice::CreateIndexBuffer()
{
	return GetBufferManager()->CreateIndexBuffer();
}

IDataBuffer *VulkanRenderDevice::CreateDataBuffer(int bindingpoint, bool ssbo, bool needsresize)
{
	return GetBufferManager()->CreateDataBuffer(bindingpoint, ssbo, needsresize);
}

void VulkanRenderDevice::SetTextureFilterMode()
{
	if (mPeerDevice) mPeerDevice->SetTextureFilterMode();
	if (mSamplerManager)
	{
		mDescriptorSetManager->ResetHWTextureSets();
		mSamplerManager->ResetHWSamplers();
	}
}

void VulkanRenderDevice::StartPrecaching()
{
	// Destroy the texture descriptors to avoid problems with potentially stale textures.
	mDescriptorSetManager->ResetHWTextureSets();
}

void VulkanRenderDevice::BlurScene(float amount)
{
	if (mPostprocess)
		mPostprocess->BlurScene(amount);
}

void VulkanRenderDevice::UpdatePalette()
{
	if (mPostprocess)
		mPostprocess->ClearTonemapPalette();
}

FTexture *VulkanRenderDevice::WipeStartScreen()
{
	SetViewportRects(nullptr);

	auto tex = new FWrapperTexture(mScreenViewport.width, mScreenViewport.height, 1);
	auto systex = static_cast<VkHardwareTexture*>(tex->GetSystemTexture());

	systex->CreateWipeTexture(mScreenViewport.width, mScreenViewport.height, "WipeStartScreen");

	return tex;
}

FTexture *VulkanRenderDevice::WipeEndScreen()
{
	GetPostprocess()->SetActiveRenderTarget();
	Draw2D();
	twod->Clear();

	auto tex = new FWrapperTexture(mScreenViewport.width, mScreenViewport.height, 1);
	auto systex = static_cast<VkHardwareTexture*>(tex->GetSystemTexture());

	systex->CreateWipeTexture(mScreenViewport.width, mScreenViewport.height, "WipeEndScreen");

	return tex;
}

void VulkanRenderDevice::CopyScreenToBuffer(int w, int h, uint8_t *data)
{
	VkTextureImage image;

	// Convert from rgba16f to rgba8 using the GPU:
	image.Image = ImageBuilder()
		.Format(VK_FORMAT_R8G8B8A8_UNORM)
		.Usage(VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
		.Size(w, h)
		.DebugName("CopyScreenToBuffer")
		.Create(device.get());

	GetPostprocess()->BlitCurrentToImage(&image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

	// Staging buffer for download
	auto staging = BufferBuilder()
		.Size(w * h * 4)
		.Usage(VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_TO_CPU)
		.DebugName("CopyScreenToBuffer")
		.Create(device.get());

	// Copy from image to buffer
	VkBufferImageCopy region = {};
	region.imageExtent.width = w;
	region.imageExtent.height = h;
	region.imageExtent.depth = 1;
	region.imageSubresource.layerCount = 1;
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	mCommands->GetDrawCommands()->copyImageToBuffer(image.Image->image, image.Layout, staging->buffer, 1, &region);

	// Submit command buffers and wait for device to finish the work
	mCommands->WaitForCommands(false);

	// Map and convert from rgba8 to rgb8
	uint8_t *dest = (uint8_t*)data;
	uint8_t *pixels = (uint8_t*)staging->Map(0, w * h * 4);
	int dindex = 0;
	for (int y = 0; y < h; y++)
	{
		int sindex = (h - y - 1) * w * 4;
		for (int x = 0; x < w; x++)
		{
			dest[dindex] = pixels[sindex];
			dest[dindex + 1] = pixels[sindex + 1];
			dest[dindex + 2] = pixels[sindex + 2];
			dindex += 3;
			sindex += 4;
		}
	}
	staging->Unmap();
}

void VulkanRenderDevice::SetActiveRenderTarget()
{
	mPostprocess->SetActiveRenderTarget();
}

TArray<uint8_t> VulkanRenderDevice::GetScreenshotBuffer(int &pitch, ESSType &color_type, float &gamma)
{
	int w = SCREENWIDTH;
	int h = SCREENHEIGHT;

	IntRect box;
	box.left = 0;
	box.top = 0;
	box.width = w;
	box.height = h;
	mPostprocess->DrawPresentTexture(box, true, true);

	TArray<uint8_t> ScreenshotBuffer(w * h * 3, true);
	CopyScreenToBuffer(w, h, ScreenshotBuffer.Data());

	pitch = w * 3;
	color_type = SS_RGB;
	gamma = 1.0f;
	return ScreenshotBuffer;
}

void VulkanRenderDevice::BeginFrame()
{
	SetViewportRects(nullptr);
	mViewpoints->Clear();
	mCommands->BeginFrame();
	mTextureManager->BeginFrame();
	mScreenBuffers->BeginFrame(screen->mScreenViewport.width, screen->mScreenViewport.height, screen->mSceneViewport.width, screen->mSceneViewport.height);
	mSaveBuffers->BeginFrame(SAVEPICWIDTH, SAVEPICHEIGHT, SAVEPICWIDTH, SAVEPICHEIGHT);
	mRenderState->BeginFrame();
	mDescriptorSetManager->BeginFrame();
}

void VulkanRenderDevice::InitLightmap(int LMTextureSize, int LMTextureCount, TArray<uint16_t>& LMTextureData)
{
	if (LMTextureData.Size() > 0)
	{
		GetTextureManager()->SetLightmap(LMTextureSize, LMTextureCount, LMTextureData);
		LMTextureData.Reset(); // We no longer need this, release the memory
	}
}

void VulkanRenderDevice::Draw2D()
{
	::Draw2D(twod, *mRenderState);
}

void VulkanRenderDevice::WaitForCommands(bool finish)
{
	mCommands->WaitForCommands(finish);
}

unsigned int VulkanRenderDevice::GetLightBufferBlockSize() const
{
	return mLights->GetBlockSize();
}

void VulkanRenderDevice::PrintStartupLog()
{
	const auto &props = device->PhysicalDevice.Properties.Properties;

	FString deviceType;
	switch (props.deviceType)
	{
	case VK_PHYSICAL_DEVICE_TYPE_OTHER: deviceType = "other"; break;
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: deviceType = "integrated gpu"; break;
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: deviceType = "discrete gpu"; break;
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: deviceType = "virtual gpu"; break;
	case VK_PHYSICAL_DEVICE_TYPE_CPU: deviceType = "cpu"; break;
	default: deviceType.Format("%d", (int)props.deviceType); break;
	}

	FString apiVersion, driverVersion;
	apiVersion.Format("%d.%d.%d", VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));
	driverVersion.Format("%d.%d.%d", VK_VERSION_MAJOR(props.driverVersion), VK_VERSION_MINOR(props.driverVersion), VK_VERSION_PATCH(props.driverVersion));
	vkversion = VK_API_VERSION_MAJOR(props.apiVersion) * 100 + VK_API_VERSION_MINOR(props.apiVersion);

	Printf("Vulkan device: " TEXTCOLOR_ORANGE "%s\n", props.deviceName);
	Printf("Vulkan device type: %s\n", deviceType.GetChars());
	Printf("Vulkan version: %s (api) %s (driver)\n", apiVersion.GetChars(), driverVersion.GetChars());

	Printf(PRINT_LOG, "Vulkan extensions:");
	for (const VkExtensionProperties &p : device->PhysicalDevice.Extensions)
	{
		Printf(PRINT_LOG, " %s", p.extensionName);
	}
	Printf(PRINT_LOG, "\n");

	const auto &limits = props.limits;
	Printf("Max. texture size: %d\n", limits.maxImageDimension2D);
	Printf("Max. uniform buffer range: %d\n", limits.maxUniformBufferRange);
	Printf("Min. uniform buffer offset alignment: %" PRIu64 "\n", limits.minUniformBufferOffsetAlignment);
}

void VulkanRenderDevice::SetLevelMesh(hwrenderer::LevelMesh* mesh)
{
	mRaytrace->SetLevelMesh(mesh);
}

void VulkanRenderDevice::UpdateShadowMap()
{
	mPostprocess->UpdateShadowMap();
}

void VulkanRenderDevice::SetSaveBuffers(bool yes)
{
	if (yes) mActiveRenderBuffers = mSaveBuffers.get();
	else mActiveRenderBuffers = mScreenBuffers.get();
}

void VulkanRenderDevice::EndEyeTiming()
{
	mCommands->EndEyeTiming();
}

void VulkanRenderDevice::BeginSceneTiming()
{
	mCommands->BeginSceneTiming();
}

void VulkanRenderDevice::EndSceneTiming(bool split)
{
	mCommands->EndSceneTiming(split);
}

void VulkanRenderDevice::ImageTransitionScene(bool unknown)
{
	mRenderState->EndRenderPass();
	mPostprocess->ImageTransitionScene(unknown);
}

FRenderState* VulkanRenderDevice::RenderState()
{
	return mRenderState.get();
}

void VulkanRenderDevice::AmbientOccludeScene(float m5)
{
	mPostprocess->AmbientOccludeScene(m5);
}

void VulkanRenderDevice::SetSceneRenderTarget(bool useSSAO)
{
	mRenderState->SetRenderTarget(&GetBuffers()->SceneColor, GetBuffers()->SceneDepthStencil.View.get(), GetBuffers()->GetWidth(), GetBuffers()->GetHeight(), VK_FORMAT_R16G16B16A16_SFLOAT, GetBuffers()->GetSceneSamples());
}

bool VulkanRenderDevice::RaytracingEnabled()
{
	// SetLevelMesh only populates the primary acceleration structure.
	return !eyeCaps.samples && vk_raytrace && device->SupportsExtension(VK_KHR_RAY_QUERY_EXTENSION_NAME);
}
