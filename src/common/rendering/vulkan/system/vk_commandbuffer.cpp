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

#include "vk_commandbuffer.h"
#include "vk_renderdevice.h"
#include "zvulkan/vulkanswapchain.h"
#include "zvulkan/vulkanbuilders.h"
#include "vulkan/textures/vk_framebuffer.h"
#include "vulkan/renderer/vk_renderstate.h"
#include "vulkan/renderer/vk_postprocess.h"
#include "hw_clock.h"
#include "printf.h"
#include "v_video.h"

EXTERN_CVAR(Int, vr_target_hz)
static int traceFrames;
CUSTOM_CVAR(Bool, vr_peer_trace, false, 0)
{
	traceFrames = self ? 20 : 0;
}

extern int rendered_commandbuffers;
int current_rendered_commandbuffers;

extern bool gpuStatActive;
extern bool keepGpuStatActive;
extern FString gpuStatOutput;

VkCommandBufferManager::VkCommandBufferManager(VulkanRenderDevice* fb) : fb(fb)
{
	mCommandPool = CommandPoolBuilder()
		.QueueFamily(fb->device->GraphicsFamily)
		.DebugName("mCommandPool")
		.Create(fb->device.get());

	for (auto& semaphore : mSubmitSemaphore)
		semaphore.reset(new VulkanSemaphore(fb->device.get()));

	for (auto& fence : mSubmitFence)
		fence.reset(new VulkanFence(fb->device.get()));

	for (int i = 0; i < maxConcurrentSubmitCount; i++)
		mSubmitWaitFences[i] = mSubmitFence[i]->fence;

	if (fb->device->GraphicsTimeQueries)
	{
		mTimestampQueryPool = QueryPoolBuilder()
			.QueryType(VK_QUERY_TYPE_TIMESTAMP, MaxTimestampQueries)
			.Create(fb->device.get());

		GetDrawCommands()->resetQueryPool(mTimestampQueryPool.get(), 0, MaxTimestampQueries);
	}
}

VkCommandBufferManager::~VkCommandBufferManager()
{
}

VulkanCommandBuffer* VkCommandBufferManager::GetTransferCommands()
{
	if (!mTransferCommands)
	{
		mTransferCommands = mCommandPool->createBuffer();
		mTransferCommands->SetDebugName("VulkanRenderDevice.mTransferCommands");
		mTransferCommands->begin();
	}
	return mTransferCommands.get();
}

VulkanCommandBuffer* VkCommandBufferManager::GetDrawCommands()
{
	if (!mDrawCommands)
	{
		mDrawCommands = mCommandPool->createBuffer();
		mDrawCommands->SetDebugName("VulkanRenderDevice.mDrawCommands");
		mDrawCommands->begin();
	}
	return mDrawCommands.get();
}

void VkCommandBufferManager::BeginSceneTiming()
{
	auto dev = fb->device.get();
	if (mScenePending || !dev->PhysicalDevice.QueueFamilies[dev->GraphicsFamily].timestampValidBits)
		return;
	if (!mSceneQueries)
		mSceneQueries = QueryPoolBuilder().QueryType(VK_QUERY_TYPE_TIMESTAMP, 3).Create(dev);

	fb->GetRenderState()->EndRenderPass();
	auto cmd = GetDrawCommands();
	cmd->resetQueryPool(mSceneQueries.get(), 0, 3);
	mEyeRecorded = false;
	cmd->writeTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, mSceneQueries.get(), 0);
	mSceneStarted = true;
}

void VkCommandBufferManager::EndEyeTiming()
{
	if (!mSceneStarted) return;
	GetDrawCommands()->writeTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, mSceneQueries.get(), 2);
	mEyeRecorded = true;
}

void VkCommandBufferManager::EndSceneTiming(bool split)
{
	if (!mSceneStarted) return;
	GetDrawCommands()->writeTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, mSceneQueries.get(), 1);
	mSceneStarted = false;
	mScenePending = true;
	mSceneSplit = split;
}

void VkCommandBufferManager::CollectSceneTiming()
{
	mScenePending = false;
	uint64_t ticks[3];
	if (!mSceneQueries->getResults(0, mEyeRecorded ? 3 : 2, sizeof(ticks), ticks, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT))
		return;

	auto& physical = fb->device->PhysicalDevice;
	auto bits = physical.QueueFamilies[fb->device->GraphicsFamily].timestampValidBits;
	uint64_t elapsed = (ticks[1] - ticks[0]) & (UINT64_MAX >> (64 - bits));
	double ms = elapsed * double(physical.Properties.Properties.limits.timestampPeriod) / 1e6;
	auto& times = fb->sceneGpuTimes[mSceneSplit];
	extern void VRBenchSample(DFrameBuffer *, bool, double, double);
	double eye = -1;
	if (mEyeRecorded)
	{
		uint64_t eyeTicks = (ticks[2] - ticks[0]) & (UINT64_MAX >> (64 - bits));
		eye = eyeTicks * double(physical.Properties.Properties.limits.timestampPeriod) / 1e6;
		auto& sample = fb->eyeGpuTimes[mSceneSplit];
		sample.total += eye;
		if (eye > sample.peak) sample.peak = eye;
		sample.count++;
	}
	VRBenchSample(fb, mSceneSplit, ms, eye);
	times.total += ms;
	if (ms > times.peak) times.peak = ms;
	times.count++;
}

void VkCommandBufferManager::BeginFrame()
{
	if (mNextTimestampQuery > 0)
	{
		GetDrawCommands()->resetQueryPool(mTimestampQueryPool.get(), 0, mNextTimestampQuery);
		mNextTimestampQuery = 0;
	}
}

void VkCommandBufferManager::FlushCommands(VulkanCommandBuffer** commands, size_t count, bool finish, bool lastsubmit)
{
	int currentIndex = mNextSubmit % maxConcurrentSubmitCount;

	if (mNextSubmit >= maxConcurrentSubmitCount)
	{
		if (vr_peer_trace)
			Printf("VR %s wait fences=%d first=%p\n", fb->device->PhysicalDevice.Properties.Properties.deviceName, 1, mSubmitWaitFences[currentIndex]);
		fb->device->vk.vkWaitForFences(fb->device->device, 1, &mSubmitFence[currentIndex]->fence, VK_TRUE, std::numeric_limits<uint64_t>::max());
		fb->device->vk.vkResetFences(fb->device->device, 1, &mSubmitFence[currentIndex]->fence);
	}

	QueueSubmit submit;

	for (size_t i = 0; i < count; i++)
		submit.AddCommandBuffer(commands[i]);

	// An asynchronous final peer submit leaves a fence outstanding but no signal.
	if (mPendingWait)
		submit.AddWait(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, mPendingWait);

	VulkanSemaphore *acquire = nullptr, *present = nullptr;

	auto framebuffers = fb->GetFramebufferManager();
	if (finish && framebuffers->PresentImageIndex != -1)
	{
		acquire = framebuffers->SwapChainImageAvailableSemaphore.get();
		present = framebuffers->RenderFinishedSemaphores[framebuffers->PresentImageIndex].get();
		submit.AddWait(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, acquire);
		submit.AddSignal(present);
	}

	auto signal = lastsubmit ? nullptr : mSubmitSemaphore[currentIndex].get();
	if (signal)
		submit.AddSignal(signal);

	if (vr_peer_trace)
	{
		auto handle = [](VulkanSemaphore* s) { return s ? s->semaphore : VK_NULL_HANDLE; };
		Printf("VR %s submit wait=%p,%p signal=%p,%p fence=%p\n", fb->device->PhysicalDevice.Properties.Properties.deviceName,
			handle(mPendingWait), handle(acquire), handle(signal), handle(present), mSubmitWaitFences[currentIndex]);
	}
	if (mTimeline) submit.AppendTimeline(mTimeline, mWaitValue, mSignalValue);
	mPendingWait = signal;

	submit.Execute(fb->device.get(), fb->device->GraphicsQueue, mSubmitFence[currentIndex].get());
	mNextSubmit++;
}

void VkCommandBufferManager::FlushCommands(bool finish, bool lastsubmit, bool uploadOnly)
{
	if (!uploadOnly)
		fb->GetRenderState()->EndRenderPass();

	// Consume a previous intermediate signal even if the drain has no more work.
	if ((!uploadOnly && mDrawCommands) || mTransferCommands || (lastsubmit && mPendingWait))
	{
		VulkanCommandBuffer* commands[2];
		size_t count = 0;

		if (mTransferCommands)
		{
			mTransferCommands->end();
			commands[count++] = mTransferCommands.get();
			TransferDeleteList->Add(std::move(mTransferCommands));
		}

		if (!uploadOnly && mDrawCommands)
		{
			mDrawCommands->end();
			commands[count++] = mDrawCommands.get();
			DrawDeleteList->Add(std::move(mDrawCommands));
		}

		FlushCommands(commands, count, finish, lastsubmit);

		current_rendered_commandbuffers += (int)count;
	}
}

void VkCommandBufferManager::WaitForCommands(bool finish, bool uploadOnly)
{
	if (finish)
	{
		Finish.Reset();
		Finish.Clock();

		fb->GetFramebufferManager()->AcquireImage();
	}

	FlushCommands(finish, true, uploadOnly);

	if (finish)
	{
		if (vr_target_hz > 0 || !fb->GetVSync())
			fb->FPSLimit();
		extern void VRBenchPresent();
		VRBenchPresent();
		fb->GetFramebufferManager()->QueuePresent();
	}

	int numWaitFences = min(mNextSubmit, (int)maxConcurrentSubmitCount);

	if (numWaitFences > 0)
	{
		if (vr_peer_trace)
			Printf("VR %s wait fences=%d first=%p\n", fb->device->PhysicalDevice.Properties.Properties.deviceName, numWaitFences, mSubmitWaitFences[0]);
		fb->device->vk.vkWaitForFences(fb->device->device, numWaitFences, mSubmitWaitFences, VK_TRUE, std::numeric_limits<uint64_t>::max());
		fb->device->vk.vkResetFences(fb->device->device, numWaitFences, mSubmitWaitFences);
	}

	// Upload-only waits can leave the timestamp writes unsubmitted.
	if (!uploadOnly && mScenePending) CollectSceneTiming();
	DeleteFrameObjects(uploadOnly);
	mNextSubmit = 0;

	if (finish)
	{
		if (vr_peer_trace && --traceFrames == 0) vr_peer_trace = false;
		Finish.Unclock();
		rendered_commandbuffers = current_rendered_commandbuffers;
		current_rendered_commandbuffers = 0;
	}
}

void VkCommandBufferManager::DeleteFrameObjects(bool uploadOnly)
{
	TransferDeleteList = std::make_unique<DeleteList>();
	if (!uploadOnly)
		DrawDeleteList = std::make_unique<DeleteList>();
}

void VkCommandBufferManager::PushGroup(const FString& name)
{
	if (!gpuStatActive)
		return;

	if (mNextTimestampQuery < MaxTimestampQueries && fb->device->GraphicsTimeQueries)
	{
		TimestampQuery q;
		q.name = name;
		q.startIndex = mNextTimestampQuery++;
		q.endIndex = 0;
		GetDrawCommands()->writeTimestamp(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, mTimestampQueryPool.get(), q.startIndex);
		mGroupStack.push_back(timeElapsedQueries.size());
		timeElapsedQueries.push_back(q);
	}
}

void VkCommandBufferManager::PopGroup()
{
	if (!gpuStatActive || mGroupStack.empty())
		return;

	TimestampQuery& q = timeElapsedQueries[mGroupStack.back()];
	mGroupStack.pop_back();

	if (mNextTimestampQuery < MaxTimestampQueries && fb->device->GraphicsTimeQueries)
	{
		q.endIndex = mNextTimestampQuery++;
		GetDrawCommands()->writeTimestamp(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, mTimestampQueryPool.get(), q.endIndex);
	}
}

void VkCommandBufferManager::UpdateGpuStats()
{
	uint64_t timestamps[MaxTimestampQueries];
	if (mNextTimestampQuery > 0)
		mTimestampQueryPool->getResults(0, mNextTimestampQuery, sizeof(uint64_t) * mNextTimestampQuery, timestamps, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);

	double timestampPeriod = fb->device->PhysicalDevice.Properties.Properties.limits.timestampPeriod;

	gpuStatOutput = "";
	for (auto& q : timeElapsedQueries)
	{
		if (q.endIndex <= q.startIndex)
			continue;

		int64_t timeElapsed = max(static_cast<int64_t>(timestamps[q.endIndex] - timestamps[q.startIndex]), (int64_t)0);
		double timeNS = timeElapsed * timestampPeriod;

		FString out;
		out.Format("%s=%04.2f ms\n", q.name.GetChars(), timeNS / 1000000.0f);
		gpuStatOutput += out;
	}
	timeElapsedQueries.clear();
	mGroupStack.clear();

	gpuStatActive = keepGpuStatActive;
	keepGpuStatActive = false;
}
