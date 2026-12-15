#pragma once

#include "gl_sysfb.h"
#include "engineerrors.h"
#include <zvulkan/vulkandevice.h>
#include <zvulkan/vulkanobjects.h>

struct FRenderViewpoint;
class VkSamplerManager;
class VkBufferManager;
class VkTextureManager;
class VkShaderManager;
class VkCommandBufferManager;
class VkDescriptorSetManager;
class VkRenderPassManager;
class VkFramebufferManager;
class VkRaytrace;
class VkRenderState;
class VkStreamBuffer;
class VkHardwareDataBuffer;
class VkHardwareTexture;
class VkRenderBuffers;
class VkPostprocess;
class SWSceneDrawer;

class VulkanRenderDevice : public SystemBaseFrameBuffer
{
	typedef SystemBaseFrameBuffer Super;


public:
	std::shared_ptr<VulkanDevice> device;

	struct EyeCaps
	{
		VkSampleCountFlags samples = 0; // zero means unpaired
		VkFormat depth = VK_FORMAT_D24_UNORM_S8_UINT;
		VkFormat normal = VK_FORMAT_A2R10G10B10_UNORM_PACK32;
		float anisotropy = 0;
		bool clip = true, clampDepth = true;
	} eyeCaps;

	std::unique_ptr<VulkanBuffer> exposureReadback;
	bool exposurePending = false;
	float sharedExposure = 1.0f;

	VkCommandBufferManager* GetCommands() { return mCommands.get(); }
	VkShaderManager *GetShaderManager() { return mShaderManager.get(); }
	VkSamplerManager *GetSamplerManager() { return mSamplerManager.get(); }
	VkBufferManager* GetBufferManager() { return mBufferManager.get(); }
	VkTextureManager* GetTextureManager() { return mTextureManager.get(); }
	VkFramebufferManager* GetFramebufferManager() { return mFramebufferManager.get(); }
	VkDescriptorSetManager* GetDescriptorSetManager() { return mDescriptorSetManager.get(); }
	VkRenderPassManager *GetRenderPassManager() { return mRenderPassManager.get(); }
	VkRaytrace* GetRaytrace() { return mRaytrace.get(); }
	VkRenderState *GetRenderState() { return mRenderState.get(); }
	VkPostprocess *GetPostprocess() { return mPostprocess.get(); }
	VkRenderBuffers *GetBuffers() { return mActiveRenderBuffers; }
	FRenderState* RenderState() override;

	unsigned int GetLightBufferBlockSize() const;

	VulkanRenderDevice(void *hMonitor, bool fullscreen, std::shared_ptr<VulkanSurface> surface);
	// peer/offscreen constructor - no window, no swapchain, for the dual-GPU bridge's
	// second device. see the .cpp for why this exists as a separate overload.
	VulkanRenderDevice(std::shared_ptr<VulkanInstance> instance, int physicalDeviceIndex);
	~VulkanRenderDevice();
	bool IsVulkan() override { return true; }

	void Update() override;

	void InitializeState() override;
	// lean init for an offscreen peer device - see the .cpp for why it can't just reuse
	// InitializeState().
	void InitializePeerResources();
	// peer only: allocates its scene render target at one eye's size (see the .cpp)
	void SetPeerEyeRenderSize(int width, int height);
	// peer only: one real textured draw into the peer's render target, read back to prove
	// it landed - see the .cpp and the vr_peer_drawtest console command.
	bool DrawPeerTestQuad(FGameTexture *tex, int clampmode);
	// peer only: re-renders the primary's finished 2D layer for this frame into the peer's
	// render target and writes it to `pngPath` - see the .cpp and vr_peer_draw2d.
	bool DrawPeer2D(F2DDrawer *drawer, const char *pngPath);
	// 3D replay (see the .cpp): DFrameBuffer hooks used by ReplaySceneOnPeer in
	// hw_entrypoint.cpp, and the readback both replays share
	DFrameBuffer *GetPeerFrameBuffer() override;
	void EndEyeTiming() override;
	void BeginSceneTiming() override;
	void EndSceneTiming(bool split) override;
	bool BeginPeerSceneReplay(DFrameBuffer *from) override;
	bool EndPeerSceneReplay(const char *pngPath) override;
	bool WriteSceneTargetToPNG(const char *pngPath, double *covered);
	// set by vr_peer_draw2d; the primary runs DrawPeer2D at the end of its next frame
	FString mPeer2DRequest;
	// the secondary GPU's device, if this machine has one and it built successfully -
	// null otherwise (single-GPU machine, or the peer failed to construct). only ever
	// set on the primary; a peer never has a peer of its own.
	VulkanRenderDevice* GetPeerDevice() const { return mPeerDevice.get(); }
	// this device's slot in FHardwareTextureContainer/FGameTexture::Material - 0 for the
	// primary, 1 for the peer. lets device-generic code (FMaterial::GetLayer and friends)
	// index the right per-device copy without needing to know about VulkanRenderDevice at
	// all - it just asks whichever fb it has for its index.
	int GetDeviceIndex() const override { return mIsPeerDevice ? 1 : 0; }
	bool CompileNextShader() override;
	void PrecacheMaterial(FMaterial *mat, int translation) override;
	void UpdatePalette() override;
	const char* DeviceName() const override;
	int Backend() override { return 1; }
	void SetTextureFilterMode() override;
	void StartPrecaching() override;
	void BeginFrame() override;
	void InitLightmap(int LMTextureSize, int LMTextureCount, TArray<uint16_t>& LMTextureData) override;
	void BlurScene(float amount) override;
	void PostProcessScene(bool swscene, int fixedcm, float flash, const std::function<void()> &afterBloomDrawEndScene2D) override;
	void AmbientOccludeScene(float m5) override;
	void SetSceneRenderTarget(bool useSSAO) override;
	void SetLevelMesh(hwrenderer::LevelMesh* mesh) override;
	void UpdateShadowMap() override;
	void SetSaveBuffers(bool yes) override;
	void ImageTransitionScene(bool unknown) override;
	void SetActiveRenderTarget() override;

	IHardwareTexture *CreateHardwareTexture(int numchannels) override;
	FMaterial* CreateMaterial(FGameTexture* tex, int scaleflags) override;
	void DuplicateTextureToPeer(FTexture* tex, int translation, int scaleflags) override;
	IVertexBuffer *CreateVertexBuffer() override;
	IIndexBuffer *CreateIndexBuffer() override;
	IDataBuffer *CreateDataBuffer(int bindingpoint, bool ssbo, bool needsresize) override;

	FTexture *WipeStartScreen() override;
	FTexture *WipeEndScreen() override;

	TArray<uint8_t> GetScreenshotBuffer(int &pitch, ESSType &color_type, float &gamma) override;

	bool GetVSync() { return mVSync; }
	void SetVSync(bool vsync) override;

	void Draw2D() override;

	void WaitForCommands(bool finish) override;

	bool RaytracingEnabled();

private:
	void RenderTextureView(FCanvasTexture* tex, std::function<void(IntRect &)> renderFunc) override;
	void PrintStartupLog();
	void CopyScreenToBuffer(int w, int h, uint8_t *data) override;

	std::unique_ptr<VkCommandBufferManager> mCommands;
	std::unique_ptr<VkBufferManager> mBufferManager;
	std::unique_ptr<VkSamplerManager> mSamplerManager;
	std::unique_ptr<VkTextureManager> mTextureManager;
	std::unique_ptr<VkFramebufferManager> mFramebufferManager;
	std::unique_ptr<VkShaderManager> mShaderManager;
	std::unique_ptr<VkRenderBuffers> mScreenBuffers;
	std::unique_ptr<VkRenderBuffers> mSaveBuffers;
	std::unique_ptr<VkPostprocess> mPostprocess;
	std::unique_ptr<VkDescriptorSetManager> mDescriptorSetManager;
	std::unique_ptr<VkRenderPassManager> mRenderPassManager;
	std::unique_ptr<VkRaytrace> mRaytrace;
	std::unique_ptr<VkRenderState> mRenderState;

	VkRenderBuffers *mActiveRenderBuffers = nullptr;

	bool mVSync = false;

	// true for a device built via the peer/offscreen constructor - the destructor checks
	// this so tearing down a peer never touches the primary's OpenXR session.
	bool mSharedXRSize = false;
	bool mIsPeerDevice = false;

	std::unique_ptr<VulkanRenderDevice> mPeerDevice;
};

class CVulkanError : public CEngineError
{
public:
	CVulkanError() : CEngineError() {}
	CVulkanError(const char* message) : CEngineError(message) {}
};
