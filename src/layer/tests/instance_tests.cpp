// SPDX-License-Identifier: MIT
// vkCreateInstance of the finished layer library, above a made-up next layer that behaves like Mesa's device-select layer:
// before there is an instance it answers vkCreateInstance and nothing else (the real one crashes on any other name).
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <gtest/gtest.h>

#include <dlfcn.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace
{

struct FakeInstance
{
	void *dispatchTable;  // a dispatchable handle starts with a pointer, which layers use as their key
};

struct NextLayer
{
	std::vector<std::string> asked;                 // names asked for without an instance, besides vkCreateInstance
	std::vector<std::vector<std::string>> created;  // the extension list of each vkCreateInstance
	std::vector<const VkLayerInstanceLink *> links; // where the chain stood in each of them
	std::string refuses;                            // an extension it does not have
	VkResult result = VK_SUCCESS;
	int table = 0;
	FakeInstance instance{&table};
};
NextLayer *g_next = nullptr;

VKAPI_ATTR void VKAPI_CALL nextDestroyInstance(VkInstance, const VkAllocationCallbacks *) {}

VKAPI_ATTR VkResult VKAPI_CALL nextCreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *, VkInstance *instance)
{
	std::vector<std::string> names(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
	auto *link = const_cast<VkLayerInstanceCreateInfo *>(static_cast<const VkLayerInstanceCreateInfo *>(info->pNext));
	g_next->created.push_back(names);
	g_next->links.push_back(link->u.pLayerInfo);
	link->u.pLayerInfo = link->u.pLayerInfo->pNext;  // as every layer does for the one below it
	if (std::find(names.begin(), names.end(), g_next->refuses) != names.end())
		return VK_ERROR_EXTENSION_NOT_PRESENT;
	if (g_next->result == VK_SUCCESS)
		*instance = reinterpret_cast<VkInstance>(&g_next->instance);
	return g_next->result;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nextGetInstanceProcAddr(VkInstance instance, const char *name)
{
	if (!std::strcmp(name, "vkCreateInstance"))
		return reinterpret_cast<PFN_vkVoidFunction>(nextCreateInstance);
	if (!instance)
		g_next->asked.push_back(name);
	if (instance && !std::strcmp(name, "vkDestroyInstance"))
		return reinterpret_cast<PFN_vkVoidFunction>(nextDestroyInstance);
	return nullptr;
}

class LayerInstance : public ::testing::Test
{
protected:
	void SetUp() override
	{
		g_next = &next;
		void *library = ::dlopen(PML_TEST_LAYER_LIBRARY, RTLD_NOW | RTLD_LOCAL);
		ASSERT_TRUE(library) << ::dlerror();
		auto negotiate = reinterpret_cast<PFN_vkNegotiateLoaderLayerInterfaceVersion>(
			::dlsym(library, "vkNegotiateLoaderLayerInterfaceVersion"));
		ASSERT_TRUE(negotiate);
		VkNegotiateLayerInterface version{LAYER_NEGOTIATE_INTERFACE_STRUCT, nullptr, 2, nullptr, nullptr, nullptr};
		ASSERT_EQ(negotiate(&version), VK_SUCCESS);
		gipa = version.pfnGetInstanceProcAddr;
	}

	VkResult create(std::vector<const char *> names)
	{
		VkLayerInstanceCreateInfo chain{};
		chain.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
		chain.function = VK_LAYER_LINK_INFO;
		chain.u.pLayerInfo = &links[0];
		VkInstanceCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
		info.pNext = &chain;
		info.enabledExtensionCount = uint32_t(names.size());
		info.ppEnabledExtensionNames = names.data();
		VkInstance instance = VK_NULL_HANDLE;
		VkResult result = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"))(&info, nullptr, &instance);
		if (result == VK_SUCCESS)
			reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"))(instance, nullptr);
		return result;
	}

	NextLayer next;
	PFN_vkGetInstanceProcAddr gipa = nullptr;
	VkLayerInstanceLink links[3] = {{&links[1], nextGetInstanceProcAddr, nullptr},
	                                {&links[2], nextGetInstanceProcAddr, nullptr},
	                                {nullptr, nextGetInstanceProcAddr, nullptr}};
	using Names = std::vector<std::string>;
};

TEST_F(LayerInstance, AsksTheNextLayerForNothingButCreateInstanceBeforeThereIsAnInstance)
{
	EXPECT_EQ(create({"VK_KHR_surface", "VK_KHR_wayland_surface"}), VK_SUCCESS);
	EXPECT_EQ(next.asked, Names{});
	ASSERT_EQ(next.created.size(), 1u);
	EXPECT_EQ(next.created[0], (Names{"VK_KHR_surface", "VK_KHR_wayland_surface", "VK_KHR_get_surface_capabilities2",
	                                  "VK_KHR_get_physical_device_properties2"}));
}

TEST_F(LayerInstance, AddsNothingTwiceAndNothingToAnAppWithoutWindows)
{
	EXPECT_EQ(create({"VK_KHR_get_surface_capabilities2", "VK_KHR_surface"}), VK_SUCCESS);
	EXPECT_EQ(create({"VK_EXT_debug_utils"}), VK_SUCCESS);
	EXPECT_EQ(create({}), VK_SUCCESS);
	EXPECT_EQ(next.created, (std::vector<Names>{{"VK_KHR_get_surface_capabilities2", "VK_KHR_surface", "VK_KHR_get_physical_device_properties2"},
	                                            {"VK_EXT_debug_utils"},
	                                            {}}));
}

TEST_F(LayerInstance, FallsBackToTheAppsOwnListWhenAnAddedExtensionIsRefused)
{
	next.refuses = "VK_KHR_get_surface_capabilities2";
	EXPECT_EQ(create({"VK_KHR_surface"}), VK_SUCCESS);
	ASSERT_EQ(next.created.size(), 2u);
	EXPECT_EQ(next.created[1], Names{"VK_KHR_surface"});
	EXPECT_EQ(next.links[0], &links[1]);
	EXPECT_EQ(next.links[1], &links[1]) << "the second try must start at the same place of the chain";
}

TEST_F(LayerInstance, LeavesTheAppsOwnErrorsAlone)
{
	next.refuses = "VK_KHR_surface";
	EXPECT_EQ(create({"VK_KHR_get_surface_capabilities2", "VK_KHR_surface", "VK_KHR_get_physical_device_properties2"}), VK_ERROR_EXTENSION_NOT_PRESENT);
	EXPECT_EQ(next.created.size(), 1u) << "nothing was added, so there is nothing to take back";
	next.refuses.clear();
	next.result = VK_ERROR_INCOMPATIBLE_DRIVER;
	EXPECT_EQ(create({"VK_KHR_surface"}), VK_ERROR_INCOMPATIBLE_DRIVER);
	EXPECT_EQ(next.created.size(), 2u);
}

} // namespace
