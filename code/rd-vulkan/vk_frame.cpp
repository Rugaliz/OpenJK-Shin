/*
===========================================================================
Copyright (C) 2013 - 2018, OpenJK contributors

This file is part of the OpenJK source code.

OpenJK is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License version 2 as
published by the Free Software Foundation.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, see <http://www.gnu.org/licenses/>.
===========================================================================
*/

// Frames of the Vulkan renderer module: acquire, record, blit the render target to the swapchain and present.
// A frame starts the first time something is drawn (or cleared) and ends in ri.WIN_Present (VK_PresentFrame).

#include "vk_renderer.h"	// (the single or multiplayer renderer)
#include "vk_priv.h"
#include <chrono>
#include <vector>
#include <unordered_map>

static void VK_FlaresCollect( void );
static void VK_FlaresCopy( void );

cvar_t *r_vkProfile;

double VK_Now( void )
{
	return std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now().time_since_epoch() ).count();
}

// says so when something that waits for the GPU took more than 2 ms
void VK_Slow( const char *what, double start )
{
	if ( r_vkProfile && r_vkProfile->integer )
	{
		const double took = VK_Now() - start;
		if ( took > 2.0 )
		{
			Com_Printf( "Vulkan: %s took %.1f ms\n", what, took );
		}
	}
}

/*
=================
GPU TIMES (r_vkProfile 2)

Timestamps written around the stages of a frame (VK_TimeBegin, VK_TimeEnd), read back when the frame's slot comes
round again (its fence waited for), and the average time of each stage over a second printed. A stage's time runs
from when the GPU finished what came before it to when it finished the stage. Best measured with r_swapInterval 0
and com_maxfps 1000: the frame's time then has no wait for the screen in it.
=================
*/
#define VK_TIMES_MAX		32		// stages a frame (two timestamps each)
#define VK_TIMES_NAMES		32		// stages told apart in the sums

static struct {
	bool			failed;							// no timestamps on this queue
	double			tickMs;							// milliseconds a tick
	uint64_t		mask;							// the bits of a timestamp that are valid
	VkQueryPool		pool[VK_FRAMES_IN_FLIGHT];
	const char		*names[VK_FRAMES_IN_FLIGHT][VK_TIMES_MAX];
	int				count[VK_FRAMES_IN_FLIGHT];		// stages begun in the frame (-1: none written)
	int				frameStage;						// the frame's own stage (in the frame being recorded)
	const char		*sumNames[VK_TIMES_NAMES];
	double			sums[VK_TIMES_NAMES];
	int				numSums;
	int				frames;
	double			since;
} times = { false, 0.0, 0, {}, {}, { -1, -1 }, -1 };

// the times of the frame that was recorded in this slot, now that the GPU is done with it, into the sums
static void VK_TimesCollect( int slot )
{
	const int count = times.count[slot];
	times.count[slot] = -1;
	if ( count <= 0 || !times.pool[slot] )
	{
		return;
	}
	uint64_t results[VK_TIMES_MAX * 2][2];	// (the value and whether it is there)
	if ( vkGetQueryPoolResults( vk.device, times.pool[slot], 0, (uint32_t)( count * 2 ), sizeof( results ), results,
			2 * sizeof( uint64_t ), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT ) < 0 )
	{
		return;
	}
	for ( int i = 0; i < count; i++ )
	{
		if ( !results[i * 2][1] || !results[i * 2 + 1][1] )
		{
			continue;	// (not ended)
		}
		const uint64_t ticks = ( results[i * 2 + 1][0] - results[i * 2][0] ) & times.mask;
		const char *name = times.names[slot][i];
		int n;
		for ( n = 0; n < times.numSums && strcmp( times.sumNames[n], name ); n++ )
		{
		}
		if ( n == times.numSums )
		{
			if ( n == VK_TIMES_NAMES )
			{
				continue;
			}
			times.sumNames[times.numSums++] = name;
			times.sums[n] = 0.0;
		}
		times.sums[n] += ticks * times.tickMs;
	}
	times.frames++;

	const double now = VK_Now();
	if ( !times.since )
	{
		times.since = now;
	}
	else if ( now - times.since >= 1000.0 )
	{
		char line[1024];
		Com_sprintf( line, sizeof( line ), "GPU ms (%d frames):", times.frames );
		for ( int n = 0; n < times.numSums; n++ )
		{
			Q_strcat( line, sizeof( line ), va( " %s %.2f%s", times.sumNames[n], times.sums[n] / times.frames, n + 1 < times.numSums ? "," : "" ) );
		}
		Com_Printf( "%s\n", line );
		times.numSums = 0;
		times.frames = 0;
		times.since = now;
	}
}

// the frame's slot is free again: what it timed is read, and the new frame's timestamps begin (vk.cmd outside a pass)
static void VK_TimesBeginFrame( void )
{
	const int slot = vk.frameIndex;
	VK_TimesCollect( slot );
	times.frameStage = -1;
	if ( !r_vkProfile || r_vkProfile->integer < 2 || times.failed )
	{
		return;
	}
	if ( !times.tickMs )
	{
		uint32_t numFamilies = 0;
		vkGetPhysicalDeviceQueueFamilyProperties( vk.physicalDevice, &numFamilies, NULL );
		std::vector<VkQueueFamilyProperties> families( numFamilies );
		vkGetPhysicalDeviceQueueFamilyProperties( vk.physicalDevice, &numFamilies, families.data() );
		VkPhysicalDeviceProperties properties;
		vkGetPhysicalDeviceProperties( vk.physicalDevice, &properties );
		const uint32_t bits = vk.queueFamily < numFamilies ? families[vk.queueFamily].timestampValidBits : 0;
		if ( !bits || properties.limits.timestampPeriod <= 0.0f )
		{
			Com_Printf( "Vulkan: the GPU has no timestamps on this queue: no GPU times\n" );
			times.failed = true;
			return;
		}
		times.mask = bits >= 64 ? ~0ull : ( 1ull << bits ) - 1;
		times.tickMs = properties.limits.timestampPeriod * 1e-6;
	}
	if ( !times.pool[slot] )
	{
		VkQueryPoolCreateInfo create = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
		create.queryType = VK_QUERY_TYPE_TIMESTAMP;
		create.queryCount = VK_TIMES_MAX * 2;
		if ( vkCreateQueryPool( vk.device, &create, NULL, &times.pool[slot] ) != VK_SUCCESS )
		{
			times.pool[slot] = VK_NULL_HANDLE;
			times.failed = true;
			return;
		}
	}
	vkCmdResetQueryPool( vk.cmd, times.pool[slot], 0, VK_TIMES_MAX * 2 );
	times.count[slot] = 0;
	times.frameStage = VK_TimeBegin( "frame" );
}

int VK_TimeBegin( const char *name )
{
	const int slot = vk.frameIndex;
	if ( !vk.frameStarted && strcmp( name, "frame" ) )
	{
		return -1;
	}
	if ( times.count[slot] < 0 || times.count[slot] >= VK_TIMES_MAX || !times.pool[slot] )
	{
		return -1;
	}
	const int stage = times.count[slot]++;
	times.names[slot][stage] = name;
	vkCmdWriteTimestamp( vk.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, times.pool[slot], (uint32_t)( stage * 2 ) );
	return stage;
}

void VK_TimeEnd( int stage )
{
	const int slot = vk.frameIndex;
	if ( stage < 0 || stage >= times.count[slot] || !times.pool[slot] )
	{
		return;
	}
	vkCmdWriteTimestamp( vk.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, times.pool[slot], (uint32_t)( stage * 2 + 1 ) );
}

void VK_ShutdownTimes( void )
{
	for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ )
	{
		if ( times.pool[i] )
		{
			vkDestroyQueryPool( vk.device, times.pool[i], NULL );
			times.pool[i] = VK_NULL_HANDLE;
		}
		times.count[i] = -1;
	}
	times.tickMs = 0.0;
	times.failed = false;
	times.numSums = times.frames = 0;
	times.since = 0.0;
}

void VK_ImageBarrier( VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
	VkImageLayout oldLayout, VkImageLayout newLayout,
	VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
	VkPipelineStageFlags dstStage, VkAccessFlags dstAccess )
{
	VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.srcAccessMask = srcAccess;
	barrier.dstAccessMask = dstAccess;
	barrier.oldLayout = oldLayout;
	barrier.newLayout = newLayout;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange.aspectMask = aspect;
	barrier.subresourceRange.levelCount = 1;
	barrier.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier( cmd, srcStage, dstStage, 0, 0, NULL, 0, NULL, 1, &barrier );
}

static void VK_BeginCommandBuffer( void )
{
	vkFrame_t *frame = &vk.frames[vk.frameIndex];
	int &count = vk.frameCommandBufferCount[vk.frameIndex];
	if ( count >= (int)( sizeof( vk.frameCommandBuffers[0] ) / sizeof( vk.frameCommandBuffers[0][0] ) ) )
	{
		// (sent that often in one frame: once all of it is done, the frame's command buffers are used again from the first)
		VK_CheckResult( vkQueueWaitIdle( vk.queue ), "vkQueueWaitIdle" );
		VK_CheckResult( vkResetCommandPool( vk.device, frame->pool, 0 ), "vkResetCommandPool" );
		count = 0;
	}
	// Made once and used again each time the pool is reset (a reset keeps them): one made every time was never given
	// back, and the driver's memory for each grew by megabytes a second until the system ran out
	if ( !vk.frameCommandBuffers[vk.frameIndex][count] )
	{
		VkCommandBufferAllocateInfo allocate = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		allocate.commandPool = frame->pool;
		allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		allocate.commandBufferCount = 1;
		VK_CheckResult( vkAllocateCommandBuffers( vk.device, &allocate, &vk.frameCommandBuffers[vk.frameIndex][count] ), "vkAllocateCommandBuffers" );
	}
	vk.cmd = vk.frameCommandBuffers[vk.frameIndex][count++];

	VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	VK_CheckResult( vkBeginCommandBuffer( vk.cmd, &begin ), "vkBeginCommandBuffer" );
	VK_ResetCommandBufferState();
}

static void VK_BeginRenderPass( bool clear )
{
	VkClearValue clearValues[2] = {};
	clearValues[0].color.float32[0] = vk.clearColor[0];
	clearValues[0].color.float32[1] = vk.clearColor[1];
	clearValues[0].color.float32[2] = vk.clearColor[2];
	clearValues[0].color.float32[3] = vk.clearColor[3];
	clearValues[1].depthStencil.depth = vk.clearDepth;
	clearValues[1].depthStencil.stencil = (uint32_t)vk.clearStencil;

	VkRenderPassBeginInfo begin = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	const bool depthOnly = vk.skipColorResolve && vk.renderPassClearDepthOnly;
	if ( depthOnly )
	{
		begin.renderPass = clear ? vk.renderPassClearDepthOnly : vk.renderPassLoadDepthOnly;
	}
	else
	{
		begin.renderPass = clear ? vk.renderPassClear : vk.renderPassLoad;
	}
	vk.passResolvesColor = !depthOnly;
	begin.framebuffer = vk.framebuffer;
	begin.renderArea.extent.width = (uint32_t)vk.width;
	begin.renderArea.extent.height = (uint32_t)vk.height;
	begin.clearValueCount = 2;
	begin.pClearValues = clearValues;
	vkCmdBeginRenderPass( vk.cmd, &begin, VK_SUBPASS_CONTENTS_INLINE );
	vk.inRenderPass = true;
	VK_ResetCommandBufferState();
}

/*
=================
VK_EnsureFrame
=================
*/
void VK_EnsureFrame( void )
{
	if ( vk.frameStarted )
	{
		return;
	}

	// vsync settings changed
	cvar_t *swapInterval = VK_CvarGet( "r_swapInterval", "1", CVAR_ARCHIVE_ND );
	cvar_t *adaptive = VK_CvarGet( "r_adaptiveVsync", "1", CVAR_ARCHIVE_ND );
	cvar_t *levelLoading = VK_CvarGet( "com_levelLoading", "0", 0 );
	if ( swapInterval->modified || adaptive->modified || levelLoading->modified )
	{
		swapInterval->modified = qfalse;
		adaptive->modified = qfalse;
		levelLoading->modified = qfalse;
		vk.swapchainDirty = true;
	}
	if ( vk.swapchainDirty )
	{
		VK_CreateSwapchain();
	}

	vkFrame_t *frame = &vk.frames[vk.frameIndex];
	if ( frame->fenceSubmitted )
	{
		const double waitStart = VK_Now();
		VK_CheckResult( vkWaitForFences( vk.device, 1, &frame->fence, VK_TRUE, UINT64_MAX ), "vkWaitForFences" );
		VK_Slow( "waiting for the frame before last", waitStart );
		frame->fenceSubmitted = false;
	}

	for ( ;; )
	{
		const VkResult result = vkAcquireNextImageKHR( vk.device, vk.swapchain, UINT64_MAX, frame->imageAvailable, VK_NULL_HANDLE, &vk.imageIndex );
		if ( result == VK_ERROR_OUT_OF_DATE_KHR )
		{
			VK_CreateSwapchain();
			continue;
		}
		if ( result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR )
		{
			VK_CheckResult( result, "vkAcquireNextImageKHR" );
		}
		break;
	}

	VK_CheckResult( vkResetCommandPool( vk.device, frame->pool, 0 ), "vkResetCommandPool" );
	vk.frameCommandBufferCount[vk.frameIndex] = 0;
	VK_FlaresCollect();
	VK_ProcessDeferredDeletes();
	VK_BeginFrameDraw();
	VK_BeginFramePost();
	vk.waitedForImage = false;
	VK_BeginCommandBuffer();
	VK_TimesBeginFrame();
	// The pass that clears is begun by the first draw (VK_EnsureRenderPass), not here: the ray tracing structure of a
	// view is built outside a pass first (VK_RT_BeginView), and a pass begun here would have been ended at once,
	// writing out and loading again every sample of a multisampled view for nothing.
	vk.clearPending = true;
	vk.frameStarted = true;
}

void VK_EnsureRenderPass( void )
{
	VK_EnsureFrame();
	if ( !vk.inRenderPass )
	{
		VK_BeginRenderPass( vk.clearPending );
		vk.clearPending = false;
	}
}

void VK_EndRenderPass( void )
{
	if ( vk.inRenderPass )
	{
		vkCmdEndRenderPass( vk.cmd );
		vk.inRenderPass = false;
		vk.colorStale = !vk.passResolvesColor;	// (a pass that resolves the colour does it for the whole frame)
	}
}

/*
=================
VK_ResolveColor

Ends the pass, and brings vk.colorImage up to what was drawn: after a pass that resolved only the depth (the shadows'
pause, vk.skipColorResolve), the multisampled colour is resolved into it now. For whatever reads the colour.
=================
*/
void VK_ResolveColor( void )
{
	VK_EndRenderPass();
	if ( !vk.colorStale )
	{
		return;
	}
	VK_ImageBarrier( vk.cmd, vk.msaaColorImage, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT );
	VK_ImageBarrier( vk.cmd, vk.colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT );
	VkImageResolve region = {};
	region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.srcSubresource.layerCount = 1;
	region.dstSubresource = region.srcSubresource;
	region.extent.width = (uint32_t)vk.width;
	region.extent.height = (uint32_t)vk.height;
	region.extent.depth = 1;
	vkCmdResolveImage( vk.cmd, vk.msaaColorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vk.colorImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );
	VK_ImageBarrier( vk.cmd, vk.msaaColorImage, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT );
	VK_ImageBarrier( vk.cmd, vk.colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT );
	vk.colorStale = false;
}

/*
=================
VK_SubmitFrame

Sends what was recorded so far. With waitIdle the work is done when this returns (for read backs), and recording
goes on in a new command buffer. The frame's last submit is made by VK_PresentFrame.
=================
*/
void VK_SubmitFrame( bool waitIdle )
{
	VK_EndRenderPass();
	VK_FlushUploads( false );	// (the texture uploads come first, the queue works in order)
	VK_CheckResult( vkEndCommandBuffer( vk.cmd ), "vkEndCommandBuffer" );

	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &vk.cmd;
	const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	if ( !vk.waitedForImage )
	{
		submit.waitSemaphoreCount = 1;
		submit.pWaitSemaphores = &vk.frames[vk.frameIndex].imageAvailable;
		submit.pWaitDstStageMask = &waitStage;
		vk.waitedForImage = true;
	}
	VK_CheckResult( vkQueueSubmit( vk.queue, 1, &submit, VK_NULL_HANDLE ), "vkQueueSubmit" );
	vk.submitSerial++;
	if ( waitIdle )
	{
		const double waitStart = VK_Now();
		VK_CheckResult( vkQueueWaitIdle( vk.queue ), "vkQueueWaitIdle" );
		VK_Slow( "waiting for the GPU (frame sent and finished)", waitStart );
	}
	VK_BeginCommandBuffer();
}

void VK_WaitIdle( void )
{
	if ( vk.device )
	{
		vkDeviceWaitIdle( vk.device );
	}
}

/*
=================
VK_LimitLatency

After a frame is presented, before the game reads the input for the next one (r_lowLatency 1). The next frame waits
for the GPU to have drawn the frame before last anyway (VK_EnsureFrame): waiting here instead, the input is read after
that wait, not before it. And with vsync, the display takes the frames one a refresh while the game makes them faster:
they would queue up to the number of swapchain images (4 here) and each would be shown that many refreshes after its
input was read. Waiting for the last but one frame to be on screen keeps at most one waiting. (A window that is not
shown may never show its frames: the wait gives up after a while.)
=================
*/
static void VK_LimitLatency( void )
{
	if ( !r_lowLatency || !r_lowLatency->integer )
	{
		return;
	}

	vkFrame_t *next = &vk.frames[vk.frameIndex];
	if ( next->fenceSubmitted )
	{
		VK_CheckResult( vkWaitForFences( vk.device, 1, &next->fence, VK_TRUE, UINT64_MAX ), "vkWaitForFences" );
		next->fenceSubmitted = false;
	}

#ifdef VK_KHR_present_wait
	const bool queues = vk.presentMode == VK_PRESENT_MODE_FIFO_KHR || vk.presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
	if ( vk.presentWait && queues && vk.presentId > vk.presentIdFirst && !vk.swapchainDirty )
	{
		const VkResult result = qvkWaitForPresentKHR( vk.device, vk.swapchain, vk.presentId - 1, 100ull * 1000 * 1000 );
		if ( result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR )
		{
			vk.swapchainDirty = true;
		}
		else if ( result != VK_SUCCESS && result != VK_TIMEOUT && result != VK_SUBOPTIMAL_KHR )
		{
			VK_CheckResult( result, "vkWaitForPresentKHR" );
		}
	}
#endif
}

/*
=================
VK_PresentFrame

Replaces ri.WIN_Present: blits the render target to the swapchain image and shows it.
=================
*/
void VK_PresentFrame( window_t *window )
{
	VK_EnsureFrame();
	VK_ResolveColor();
	VK_FlushUploads( false );
	VK_FlaresCopy();

	vkFrame_t *frame = &vk.frames[vk.frameIndex];
	VkImage target = vk.swapchainImages[vk.imageIndex];

	VK_ImageBarrier( vk.cmd, vk.colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT );
	VK_ImageBarrier( vk.cmd, target, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT );

	VkImageBlit blit = {};
	blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	blit.srcSubresource.layerCount = 1;
	blit.srcOffsets[1].x = vk.width;
	blit.srcOffsets[1].y = vk.height;
	blit.srcOffsets[1].z = 1;
	blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	blit.dstSubresource.layerCount = 1;
	blit.dstOffsets[1].x = (int32_t)vk.swapchainExtent.width;
	blit.dstOffsets[1].y = (int32_t)vk.swapchainExtent.height;
	blit.dstOffsets[1].z = 1;
	const bool sameSize = (int)vk.swapchainExtent.width == vk.width && (int)vk.swapchainExtent.height == vk.height;
	vkCmdBlitImage( vk.cmd, vk.colorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		1, &blit, sameSize ? VK_FILTER_NEAREST : VK_FILTER_LINEAR );

	VK_ImageBarrier( vk.cmd, target, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0 );
	VK_ImageBarrier( vk.cmd, vk.colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT );

	VK_TimeEnd( times.frameStage );
	VK_CheckResult( vkEndCommandBuffer( vk.cmd ), "vkEndCommandBuffer" );

	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &vk.cmd;
	const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	if ( !vk.waitedForImage )
	{
		submit.waitSemaphoreCount = 1;
		submit.pWaitSemaphores = &frame->imageAvailable;
		submit.pWaitDstStageMask = &waitStage;
	}
	submit.signalSemaphoreCount = 1;
	submit.pSignalSemaphores = &vk.renderFinished[vk.imageIndex];
	VK_CheckResult( vkResetFences( vk.device, 1, &frame->fence ), "vkResetFences" );
	VK_CheckResult( vkQueueSubmit( vk.queue, 1, &submit, frame->fence ), "vkQueueSubmit" );
	frame->fenceSubmitted = true;
	vk.submitSerial++;
	vk.frameCounter++;

	VkPresentInfoKHR present = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
	present.waitSemaphoreCount = 1;
	present.pWaitSemaphores = &vk.renderFinished[vk.imageIndex];
	present.swapchainCount = 1;
	present.pSwapchains = &vk.swapchain;
	present.pImageIndices = &vk.imageIndex;
#ifdef VK_KHR_present_wait
	VkPresentIdKHR presentId = { VK_STRUCTURE_TYPE_PRESENT_ID_KHR };
	if ( vk.presentWait )
	{
		vk.presentId++;
		presentId.swapchainCount = 1;
		presentId.pPresentIds = &vk.presentId;
		present.pNext = &presentId;
	}
#endif
	const VkResult result = vkQueuePresentKHR( vk.queue, &present );
	if ( result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR )
	{
		vk.swapchainDirty = true;
	}
	else
	{
		VK_CheckResult( result, "vkQueuePresentKHR" );
	}

	if ( r_vkProfile && r_vkProfile->integer )
	{
		static double lastPresent;
		const double now = VK_Now();
		if ( lastPresent && now - lastPresent > 40.0 && now - lastPresent < 3000.0 )
		{
			Com_Printf( "Vulkan: %.0f ms between two frames\n", now - lastPresent );
		}
		lastPresent = now;
	}

	vk.frameStarted = false;
	vk.inRenderPass = false;
	vk.frameIndex = ( vk.frameIndex + 1 ) % VK_FRAMES_IN_FLIGHT;

	VK_LimitLatency();
}

// The buffer the GPU copies into for read backs, kept between calls. It is in cached host memory: the CPU reads
// memory that is not cached (what the upload buffers use) many times slower, which made a screenshot take over 100 ms.
static VkBuffer			readbackBuffer;
static VkDeviceMemory	readbackMemory;
static VkDeviceSize		readbackSize;
static byte				*readbackMapped;
static bool				readbackCoherent;

static void EnsureReadback( VkDeviceSize size )
{
	if ( readbackSize >= size )
	{
		return;
	}
	VK_ShutdownReadback();
	VkBufferCreateInfo bufferInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bufferInfo.size = size;
	bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VK_CheckResult( vkCreateBuffer( vk.device, &bufferInfo, NULL, &readbackBuffer ), "vkCreateBuffer" );
	VkMemoryRequirements requirements;
	vkGetBufferMemoryRequirements( vk.device, readbackBuffer, &requirements );

	const VkMemoryPropertyFlags wanted[3] = {
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT };
	uint32_t type = 0xFFFFFFFFu;
	for ( int i = 0; i < 3 && type == 0xFFFFFFFFu; i++ )
	{
		for ( uint32_t t = 0; t < vk.memoryProperties.memoryTypeCount; t++ )
		{
			if ( ( requirements.memoryTypeBits & ( 1u << t ) ) && ( vk.memoryProperties.memoryTypes[t].propertyFlags & wanted[i] ) == wanted[i] )
			{
				type = t;
				readbackCoherent = ( wanted[i] & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ) != 0;
				break;
			}
		}
	}
	if ( type == 0xFFFFFFFFu )
	{
		ri.Error( ERR_FATAL, "Vulkan: no memory for read backs" );
	}
	VkMemoryAllocateInfo allocate = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	allocate.allocationSize = requirements.size;
	allocate.memoryTypeIndex = type;
	VK_CheckResult( vkAllocateMemory( vk.device, &allocate, NULL, &readbackMemory ), "vkAllocateMemory" );
	VK_CheckResult( vkBindBufferMemory( vk.device, readbackBuffer, readbackMemory, 0 ), "vkBindBufferMemory" );
	void *mapped;
	VK_CheckResult( vkMapMemory( vk.device, readbackMemory, 0, requirements.size, 0, &mapped ), "vkMapMemory" );
	readbackMapped = (byte *)mapped;
	readbackSize = requirements.size;
}

void VK_ShutdownReadback( void )
{
	if ( readbackBuffer )
	{
		vkDeviceWaitIdle( vk.device );
		vkUnmapMemory( vk.device, readbackMemory );
		vkDestroyBuffer( vk.device, readbackBuffer, NULL );
		vkFreeMemory( vk.device, readbackMemory, NULL );
	}
	readbackBuffer = VK_NULL_HANDLE;
	readbackMemory = VK_NULL_HANDLE;
	readbackMapped = NULL;
	readbackSize = 0;
}

// what the GPU wrote is seen by the CPU
static void ReadbackInvalidate( VkDeviceSize size )
{
	if ( !readbackCoherent )
	{
		VkMappedMemoryRange range = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
		range.memory = readbackMemory;
		range.size = VK_WHOLE_SIZE;
		vkInvalidateMappedMemoryRanges( vk.device, 1, &range );
	}
}

/*
=================
VK_ReadPixels

glReadPixels of the colour buffer as it is now (the frame is sent and waited for). Rows go bottom to top like OpenGL.
=================
*/
void VK_ReadPixels( int x, int y, int width, int height, GLenum format, GLenum type, void *pixels )
{
	if ( width <= 0 || height <= 0 || type != GL_UNSIGNED_BYTE || ( format != GL_RGB && format != GL_RGBA ) )
	{
		return;
	}
	if ( x < 0 || y < 0 || x + width > vk.width || y + height > vk.height )
	{
		return;
	}

	VK_EnsureFrame();
	VK_ResolveColor();

	const VkDeviceSize size = (VkDeviceSize)width * height * 4;
	EnsureReadback( size );

	VK_ImageBarrier( vk.cmd, vk.colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT );
	VkBufferImageCopy region = {};
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.layerCount = 1;
	region.imageOffset.x = x;
	region.imageOffset.y = vk.height - ( y + height );
	region.imageExtent.width = (uint32_t)width;
	region.imageExtent.height = (uint32_t)height;
	region.imageExtent.depth = 1;
	vkCmdCopyImageToBuffer( vk.cmd, vk.colorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer, 1, &region );
	VK_ImageBarrier( vk.cmd, vk.colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT );
	VK_SubmitFrame( true );
	ReadbackInvalidate( size );

	const double convertStart = VK_Now();
	const byte *source = readbackMapped;
	byte *out = (byte *)pixels;
	const int outBytes = format == GL_RGBA ? 4 : 3;
	// GL packs rows to GL_PACK_ALIGNMENT, which the renderer leaves at its default of 4
	const int packAlignment = 4;
	const int rowBytes = ( ( width * outBytes + packAlignment - 1 ) / packAlignment ) * packAlignment;
	for ( int row = 0; row < height; row++ )
	{
		const byte *in = source + (size_t)( height - 1 - row ) * width * 4;
		byte *dest = out + (size_t)row * rowBytes;
		if ( outBytes == 4 )
		{
			memcpy( dest, in, (size_t)width * 4 );
		}
		else
		{
			for ( int col = 0; col < width; col++ )
			{
				dest[col * 3 + 0] = in[col * 4 + 0];
				dest[col * 3 + 1] = in[col * 4 + 1];
				dest[col * 3 + 2] = in[col * 4 + 2];
			}
		}
	}
	VK_Slow( "turning the screen read back into pixels", convertStart );
}

/*
=================
VK_ReadDepth

glReadPixels of one depth value (the flares ask whether something is in front of them), 0 (near) to 1 (far).
=================
*/
float VK_ReadDepth( int x, int y )
{
	if ( x < 0 || y < 0 || x >= vk.width || y >= vk.height )
	{
		return 1.0f;
	}

	VK_EnsureFrame();
	VK_EndRenderPass();

	EnsureReadback( 16 );
	VkBuffer buffer = readbackBuffer;

	const VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	VK_ImageBarrier( vk.cmd, vk.depthImage, aspects, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT );
	VkBufferImageCopy region = {};
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	region.imageSubresource.layerCount = 1;
	region.imageOffset.x = x;
	region.imageOffset.y = vk.height - 1 - y;
	region.imageExtent.width = 1;
	region.imageExtent.height = 1;
	region.imageExtent.depth = 1;
	vkCmdCopyImageToBuffer( vk.cmd, vk.depthImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region );
	VK_ImageBarrier( vk.cmd, vk.depthImage, aspects, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT );
	VK_SubmitFrame( true );

	ReadbackInvalidate( 16 );
	const void *mapped = readbackMapped;
	float depth;
	if ( vk.depthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT )
	{
		depth = *(const float *)mapped;
	}
	else
	{
		// (24 bit depth comes out in the low bits of a 32 bit texel)
		depth = (float)( *(const unsigned int *)mapped & 0xFFFFFFu ) / 16777215.0f;
	}
	return depth;
}

/*
=============================================================================

FLARES

A flare is drawn when nothing is in front of it: the original reads the depth at its pixel as it is drawn
(glReadPixels). Here that sent the frame so far and waited for the GPU, once for each flare in view: slow, and a level
with many (t1_sour has 36) used up the frame's command buffers. Now the pixels of the frame's flares are copied
together when the frame is shown, without waiting, and each flare goes by its own from two frames before (the frame
with the same index, waited for before this one began): about 14 ms at 144 frames a second, too little to see.

=============================================================================
*/

#define VK_MAX_FLARES	256

typedef struct {
	const void	*key;
	int			x, y;
	float		eyeZ, proj10, proj11, proj14;
} vkFlareRead_t;

static struct {
	VkBuffer		buffer[VK_FRAMES_IN_FLIGHT];
	VkDeviceMemory	memory[VK_FRAMES_IN_FLIGHT];
	const byte		*mapped[VK_FRAMES_IN_FLIGHT];
	vkFlareRead_t	reads[VK_FRAMES_IN_FLIGHT][VK_MAX_FLARES];
	int				count[VK_FRAMES_IN_FLIGHT];		// asked for in the frame being recorded with that index
	int				copied[VK_FRAMES_IN_FLIGHT];	// of them, copied when it was shown
} flares;

static std::unordered_map<const void *, bool> flareVisible;	// by key: what the last depth read said

static bool EnsureFlareBuffer( int index )
{
	if ( flares.buffer[index] )
	{
		return true;
	}
	VkBufferCreateInfo bufferInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bufferInfo.size = VK_MAX_FLARES * sizeof( uint32_t );
	bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if ( vkCreateBuffer( vk.device, &bufferInfo, NULL, &flares.buffer[index] ) != VK_SUCCESS )
	{
		flares.buffer[index] = VK_NULL_HANDLE;
		return false;
	}
	VkMemoryRequirements requirements;
	vkGetBufferMemoryRequirements( vk.device, flares.buffer[index], &requirements );
	const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	uint32_t type = 0xFFFFFFFFu;
	for ( uint32_t t = 0; t < vk.memoryProperties.memoryTypeCount && type == 0xFFFFFFFFu; t++ )
	{
		if ( ( requirements.memoryTypeBits & ( 1u << t ) ) && ( vk.memoryProperties.memoryTypes[t].propertyFlags & wanted ) == wanted )
		{
			type = t;
		}
	}
	VkMemoryAllocateInfo allocate = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	allocate.allocationSize = requirements.size;
	allocate.memoryTypeIndex = type;
	void *mapped = NULL;
	if ( type == 0xFFFFFFFFu || vkAllocateMemory( vk.device, &allocate, NULL, &flares.memory[index] ) != VK_SUCCESS )
	{
		vkDestroyBuffer( vk.device, flares.buffer[index], NULL );
		flares.buffer[index] = VK_NULL_HANDLE;
		flares.memory[index] = VK_NULL_HANDLE;
		return false;
	}
	VK_CheckResult( vkBindBufferMemory( vk.device, flares.buffer[index], flares.memory[index], 0 ), "vkBindBufferMemory" );
	VK_CheckResult( vkMapMemory( vk.device, flares.memory[index], 0, requirements.size, 0, &mapped ), "vkMapMemory" );
	flares.mapped[index] = (const byte *)mapped;
	return true;
}

// as a frame begins (the one before with its index is done): what its flares' pixels said
static void VK_FlaresCollect( void )
{
	const int index = vk.frameIndex;
	for ( int i = 0; i < flares.copied[index] && flares.mapped[index]; i++ )
	{
		const vkFlareRead_t *read = &flares.reads[index][i];
		const uint32_t texel = ( (const uint32_t *)flares.mapped[index] )[i];
		float depth;
		if ( vk.depthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT )
		{
			memcpy( &depth, &texel, sizeof( depth ) );
		}
		else
		{
			depth = (float)( texel & 0xFFFFFFu ) / 16777215.0f;	// (24 bit depth comes out in the low bits)
		}
		// (as RB_TestZFlare: the eye distance of what is there, against the flare's own)
		const float screenZ = read->proj14 / ( ( 2.0f * depth - 1.0f ) * read->proj11 - read->proj10 );
		flareVisible[read->key] = ( -read->eyeZ - -screenZ ) < 24.0f;
	}
	flares.count[index] = 0;
	flares.copied[index] = 0;
}

// as the frame is shown (its views drawn, out of the render pass): the depth at the flares' pixels, copied together
static void VK_FlaresCopy( void )
{
	const int index = vk.frameIndex;
	const int count = flares.count[index];
	if ( !count || !EnsureFlareBuffer( index ) )
	{
		return;
	}
	VkBufferImageCopy regions[VK_MAX_FLARES];
	for ( int i = 0; i < count; i++ )
	{
		VkBufferImageCopy &region = regions[i];
		memset( &region, 0, sizeof( region ) );
		region.bufferOffset = (VkDeviceSize)i * sizeof( uint32_t );
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		region.imageSubresource.layerCount = 1;
		region.imageOffset.x = flares.reads[index][i].x;
		region.imageOffset.y = vk.height - 1 - flares.reads[index][i].y;
		region.imageExtent.width = 1;
		region.imageExtent.height = 1;
		region.imageExtent.depth = 1;
	}
	const VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	VK_ImageBarrier( vk.cmd, vk.depthImage, aspects, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT );
	vkCmdCopyImageToBuffer( vk.cmd, vk.depthImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, flares.buffer[index], (uint32_t)count, regions );
	VK_ImageBarrier( vk.cmd, vk.depthImage, aspects, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT );
	// (for the host, which reads them once the frame's fence says it is done: VK_FlaresCollect)
	VkMemoryBarrier toHost = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
	toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
	vkCmdPipelineBarrier( vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, NULL, 0, NULL );
	flares.copied[index] = count;
}

bool VK_FlareVisible( const void *key, int x, int y, float eyeZ, float proj10, float proj11, float proj14 )
{
	VK_EnsureFrame();
	const int index = vk.frameIndex;
	if ( x >= 0 && y >= 0 && x < vk.width && y < vk.height && flares.count[index] < VK_MAX_FLARES )
	{
		const vkFlareRead_t read = { key, x, y, eyeZ, proj10, proj11, proj14 };
		flares.reads[index][flares.count[index]++] = read;
	}
	const auto found = flareVisible.find( key );
	return found != flareVisible.end() && found->second;	// (not known yet: not drawn, for the first two frames)
}

void VK_ShutdownFlares( void )
{
	for ( int i = 0; i < VK_FRAMES_IN_FLIGHT; i++ )
	{
		if ( flares.buffer[i] )
		{
			vkUnmapMemory( vk.device, flares.memory[i] );
			vkDestroyBuffer( vk.device, flares.buffer[i], NULL );
			vkFreeMemory( vk.device, flares.memory[i], NULL );
		}
	}
	memset( &flares, 0, sizeof( flares ) );
	flareVisible.clear();
}
