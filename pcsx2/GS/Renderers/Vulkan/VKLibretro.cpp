// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "VKLibretro.h"

#include "common/Console.h"

#include <condition_variable>
#include <deque>
#include <cstring>
#include <mutex>
#include <vector>

// Only the retro_hw_render_interface_vulkan layout is needed here; pull it
// from the core frontend's bundled header.
#define VK_NO_PROTOTYPES
#include "libretro_vulkan.h"

namespace VKLibretro
{
	bool Active = false;
	InitInfo Init;

	static retro_hw_render_interface_vulkan* s_hw_render = nullptr;

	static PFN_vkGetInstanceProcAddr s_vkGetInstanceProcAddr_org;
	static PFN_vkGetDeviceProcAddr s_vkGetDeviceProcAddr_org;
	static PFN_vkCreateDevice s_vkCreateDevice_org;
	static PFN_vkQueueSubmit s_vkQueueSubmit_org;

	static void AddNameUnique(std::vector<const char*>& list, const char* value)
	{
		for (const char* name : list)
		{
			if (!std::strcmp(value, name))
				return;
		}
		list.push_back(value);
	}

	// Merge the frontend's required device layers/extensions/features into
	// whatever GSDeviceVK asked for, and remember the created device so the
	// negotiation callback can return it to the frontend.
	static VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice_libretro(VkPhysicalDevice physicalDevice,
		const VkDeviceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDevice* pDevice)
	{
		VkDeviceCreateInfo info = *pCreateInfo;
		std::vector<const char*> layers(info.ppEnabledLayerNames, info.ppEnabledLayerNames + info.enabledLayerCount);
		std::vector<const char*> exts(
			info.ppEnabledExtensionNames, info.ppEnabledExtensionNames + info.enabledExtensionCount);

		for (unsigned i = 0; i < Init.num_required_device_layers; i++)
			AddNameUnique(layers, Init.required_device_layers[i]);
		for (unsigned i = 0; i < Init.num_required_device_extensions; i++)
			AddNameUnique(exts, Init.required_device_extensions[i]);

		// pEnabledFeatures may be null when features come in through pNext
		// (VkPhysicalDeviceFeatures2); only merge the plain struct case.
		VkPhysicalDeviceFeatures features{};
		if (info.pEnabledFeatures)
			features = *info.pEnabledFeatures;
		if (Init.required_features)
		{
			for (unsigned i = 0; i < sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32); i++)
			{
				if (reinterpret_cast<const VkBool32*>(Init.required_features)[i])
					reinterpret_cast<VkBool32*>(&features)[i] = VK_TRUE;
			}
		}

		info.enabledLayerCount = static_cast<uint32_t>(layers.size());
		info.ppEnabledLayerNames = info.enabledLayerCount ? layers.data() : nullptr;
		info.enabledExtensionCount = static_cast<uint32_t>(exts.size());
		info.ppEnabledExtensionNames = info.enabledExtensionCount ? exts.data() : nullptr;
		if (info.pEnabledFeatures || Init.required_features)
			info.pEnabledFeatures = &features;

		const VkResult res = s_vkCreateDevice_org(physicalDevice, &info, pAllocator, pDevice);
		if (res == VK_SUCCESS)
			Init.device = *pDevice;
		return res;
	}

	// The graphics queue is shared with the frontend; every submit must hold
	// its queue lock.
	static VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit_libretro(
		VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence)
	{
		if (s_hw_render)
			s_hw_render->lock_queue(s_hw_render->handle);
		const VkResult res = s_vkQueueSubmit_org(queue, submitCount, pSubmits, fence);
		if (s_hw_render)
			s_hw_render->unlock_queue(s_hw_render->handle);
		return res;
	}

	static VKAPI_ATTR PFN_vkVoidFunction Intercept(PFN_vkVoidFunction fptr, const char* pName);

	static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr_libretro(VkDevice device, const char* pName)
	{
		PFN_vkVoidFunction fptr = s_vkGetDeviceProcAddr_org(device, pName);
		if (!fptr)
			return fptr;
		return Intercept(fptr, pName);
	}

	static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr_libretro(
		VkInstance instance, const char* pName)
	{
		// The frontend's loader once it has handed its instance over: that instance may belong to
		// another Vulkan driver than the library this core opened (游典's GPU 驱动: Turnip loaded
		// through libadrenotools), and a function from one loader called with the other's instance
		// does not work. With the handheld's own driver the two are the same library.
		const PFN_vkGetInstanceProcAddr gipa =
			(Init.get_instance_proc_addr && instance != VK_NULL_HANDLE && instance == Init.instance) ?
				Init.get_instance_proc_addr : s_vkGetInstanceProcAddr_org;
		PFN_vkVoidFunction fptr = gipa(instance, pName);
		if (!fptr)
			return fptr;
		return Intercept(fptr, pName);
	}

	static VKAPI_ATTR PFN_vkVoidFunction Intercept(PFN_vkVoidFunction fptr, const char* pName)
	{
		if (!std::strcmp(pName, "vkGetDeviceProcAddr"))
		{
			s_vkGetDeviceProcAddr_org = reinterpret_cast<PFN_vkGetDeviceProcAddr>(fptr);
			return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr_libretro);
		}
		if (!std::strcmp(pName, "vkCreateDevice"))
		{
			s_vkCreateDevice_org = reinterpret_cast<PFN_vkCreateDevice>(fptr);
			return reinterpret_cast<PFN_vkVoidFunction>(vkCreateDevice_libretro);
		}
		if (!std::strcmp(pName, "vkQueueSubmit"))
		{
			s_vkQueueSubmit_org = reinterpret_cast<PFN_vkQueueSubmit>(fptr);
			return reinterpret_cast<PFN_vkVoidFunction>(vkQueueSubmit_libretro);
		}
		return fptr;
	}

	void InstallWraps()
	{
		s_vkGetInstanceProcAddr_org = vkGetInstanceProcAddr;
		vkGetInstanceProcAddr = vkGetInstanceProcAddr_libretro;
	}

	void SetHWRenderInterface(void* iface)
	{
		s_hw_render = static_cast<retro_hw_render_interface_vulkan*>(iface);
	}

	void* GetHWRenderInterface()
	{
		return s_hw_render;
	}

	static std::mutex s_frame_mutex;
	static std::condition_variable s_frame_consumed_cv;
	static std::deque<Frame> s_frames;
	static bool s_pacing = false;

	// 游典: the GS runs one frame ahead. It had waited after every frame until retro_run took that one,
	// so a frame that took 18 ms instead of 15 held the GS — and the EE behind it — until the next poll:
	// the game itself slowed near full load (RP Duo, 芒米 Pocket Max 54 → 38 fps with CPU and GPU not full).
	// Now one published frame may wait while the next is drawn (a fourth backbuffer keeps the one the
	// frontend is still copying out of reach); retro_run takes them oldest first. Cost: up to a frame of latency.
	void PublishFrame(const Frame& frame)
	{
		std::unique_lock<std::mutex> lock(s_frame_mutex);
		// (pacing off: only the newest is kept)
		if (!s_pacing)
			s_frames.clear();
		s_frames.push_back(frame);
		s_frame_consumed_cv.wait(lock, []() { return !s_pacing || s_frames.size() <= 1; });
	}

	bool ConsumeFrame(Frame* out_frame)
	{
		std::lock_guard<std::mutex> lock(s_frame_mutex);
		while (!s_frames.empty() && s_frames.front().image == VK_NULL_HANDLE)
			s_frames.pop_front();
		if (s_frames.empty())
			return false;
		*out_frame = s_frames.front();
		s_frames.pop_front();
		s_frame_consumed_cv.notify_all();
		return true;
	}

	void SetPacing(bool enabled)
	{
		std::lock_guard<std::mutex> lock(s_frame_mutex);
		s_pacing = enabled;
		if (!enabled)
			s_frame_consumed_cv.notify_all();
	}

	void AbortPacing()
	{
		SetPacing(false);
	}

	void Shutdown()
	{
		Init = InitInfo();
		s_hw_render = nullptr;
		std::lock_guard<std::mutex> lock(s_frame_mutex);
		s_frames.clear();
		s_pacing = false;
		s_frame_consumed_cv.notify_all();
	}
} // namespace VKLibretro
