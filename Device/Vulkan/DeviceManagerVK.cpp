#include "Engine/Engine.h"
#include "../DeviceManager.h"
#include "../CommandListManager.h"
#include "../ResourceManager.h"
#include "../RenderThreads.h"
#include "../PipelineManager.h"
#include "Engine/Renderer/Window/Window.h"
#include "Engine/Renderer/RTX/RTX_Utils.h"
#include "Engine/Renderer/Packets/Packet.h"
#include "Engine/Timer/Timer.h"
#include "Engine/Editor/Adjustables/Adjustables.h"
#include <set>
#include <algorithm>

// Read on the rendering thread at frame start; a change rebuilds the swapchain (see InitFrame).
ADJUSTABLE("VSync", bool, gs_bVSync, true, false, true, "Display")
// Frame pacing tests. 0 keeps the normal choice; modes are 1 FIFO, 2 FIFO relaxed, 3 mailbox, 4 immediate.
ADJUSTABLE("Present mode override", int, gs_nPresentModeOverride, 0, 0, 4, "Display")
ADJUSTABLE("Swapchain images override", int, gs_nSwapchainImagesOverride, 0, 0, 4, "Display")

unsigned int CDeviceManager::ms_FrameIndex = 0;
unsigned int CDeviceManager::ms_SwapchainImageIndex = 0;

thread_local static ProgramHandle		ms_ActiveProgramId;
thread_local int	gs_ActiveViewport[4] = { 0, 0, 0, 0 };

VkInstance				CDeviceManager::ms_pInstance		= VK_NULL_HANDLE;
VkPhysicalDevice		CDeviceManager::ms_pPhysicalDevice	= VK_NULL_HANDLE;
VkDevice				CDeviceManager::ms_pDevice			= VK_NULL_HANDLE;
VkQueue					CDeviceManager::ms_pPresentQueue	= VK_NULL_HANDLE;
VkSurfaceKHR			CDeviceManager::ms_pSurface			= VK_NULL_HANDLE;
VkSwapchainKHR			CDeviceManager::ms_pSwapchain		= VK_NULL_HANDLE;

unsigned int			CDeviceManager::ms_nWidth;
unsigned int			CDeviceManager::ms_nHeight;

std::vector<VkImage>		CDeviceManager::ms_SwapchainImages;
std::vector<VkImageView>	CDeviceManager::ms_SwapchainImageViews;
VkFormat					CDeviceManager::ms_SwapchainImageFormat;
VkExtent2D					CDeviceManager::ms_SwapchainImageExtent;

uint32_t				CDeviceManager::ms_GraphicsQueueFamilyIndex;


// Per-image semaphores. Sizing both pools to swapchainImageCount and keying
// them by the actually-acquired image index gives sync validation an
// unambiguous chain "prior present of image I → acquire of I signals
// imageAcquire[I] → submit waits imageAcquire[I] → present waits
// renderComplete[I]". Per-frame semaphores (sized to ms_FrameCount = 2) can't
// prove that chain when the swapchain has more images than frames-in-flight,
// which is the typical AMD case (3 swapchain images) and the source of the
// remaining WRITE_AFTER_PRESENT validator hazards.
//
// g_spareAcquireSemaphore solves the chicken-and-egg of vkAcquireNextImageKHR
// needing a semaphore as input before it returns the image index — see
// InitFrame for the swap pattern.
std::vector<VkSemaphore>	g_imageAcquireSemaphores;
VkSemaphore					g_spareAcquireSemaphore = VK_NULL_HANDLE;
std::vector<VkSemaphore>	g_renderCompleteSemaphores;

VkFence			g_inFlightFences[CDeviceManager::ms_FrameCount];

bool			g_FirstFrame[CDeviceManager::ms_FrameCount] = { true };

bool			g_bSwapchainVSync = true;		// what the current swapchain was created with.
int				g_nSwapchainPresentModeOverride = 0;
int				g_nSwapchainImagesOverride = 0;
VkPresentModeKHR g_SwapchainPresentMode = VK_PRESENT_MODE_FIFO_KHR;


PFN_vkGetBufferDeviceAddressKHR							CDeviceManager::vkGetBufferDeviceAddressKHR;
PFN_vkCreateAccelerationStructureKHR					CDeviceManager::vkCreateAccelerationStructureKHR;
PFN_vkDestroyAccelerationStructureKHR					CDeviceManager::vkDestroyAccelerationStructureKHR;
PFN_vkGetAccelerationStructureBuildSizesKHR				CDeviceManager::vkGetAccelerationStructureBuildSizesKHR;
PFN_vkGetAccelerationStructureDeviceAddressKHR			CDeviceManager::vkGetAccelerationStructureDeviceAddressKHR;
PFN_vkCmdBuildAccelerationStructuresKHR					CDeviceManager::vkCmdBuildAccelerationStructuresKHR;
PFN_vkBuildAccelerationStructuresKHR					CDeviceManager::vkBuildAccelerationStructuresKHR;
PFN_vkCmdWriteAccelerationStructuresPropertiesKHR		CDeviceManager::vkCmdWriteAccelerationStructuresPropertiesKHR;
PFN_vkCmdCopyAccelerationStructureKHR					CDeviceManager::vkCmdCopyAccelerationStructureKHR;
PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR	CDeviceManager::vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR;
PFN_vkCmdTraceRaysKHR									CDeviceManager::vkCmdTraceRaysKHR;
PFN_vkGetRayTracingShaderGroupHandlesKHR				CDeviceManager::vkGetRayTracingShaderGroupHandlesKHR;
PFN_vkCreateRayTracingPipelinesKHR						CDeviceManager::vkCreateRayTracingPipelinesKHR;

VkDebugUtilsMessengerEXT gs_debugMessenger;

bool gs_ValidationSupported = false;
bool gs_bExtensionsSupported = false;

#ifdef _WIN32
extern HINSTANCE g_hInstance;
#endif

extern ETextureFormat ConvertFormat(VkFormat format);

const std::vector<const char*> validationLayers = {
	"VK_LAYER_KHRONOS_validation"
};


#define BUFFER_OFFSET(i) ((char *)NULL + (i))

static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity, VkDebugUtilsMessageTypeFlagsEXT messageType, const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData, void* pUserData)
{
	std::cerr << "validation layer: " << pCallbackData->pMessage << std::endl;

	// Mirror to the VS Output window — std::cerr is invisible when the app is
	// launched without a console subsystem.
#ifdef _WIN32
	OutputDebugStringA("[vk] ");
	OutputDebugStringA(pCallbackData->pMessage);
	OutputDebugStringA("\n");
#endif

	return VK_FALSE;
}

VkResult CreateDebugUtilsMessengerEXT(VkInstance instance, const VkDebugUtilsMessengerCreateInfoEXT* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDebugUtilsMessengerEXT* pDebugMessenger) 
{
	auto func = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT");

	if (func != nullptr) 
	{
		return func(instance, pCreateInfo, pAllocator, pDebugMessenger);
	}
	else 
	{
		return VK_ERROR_EXTENSION_NOT_PRESENT;
	}
}

void DestroyDebugUtilsMessengerEXT(VkInstance instance, VkDebugUtilsMessengerEXT debugMessenger, const VkAllocationCallbacks* pAllocator) 
{
	auto func = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT");

	if (func != nullptr) 
	{
		func(instance, debugMessenger, pAllocator);
	}
}


void populateDebugMessengerCreateInfo(VkDebugUtilsMessengerCreateInfoEXT& createInfo) 
{
	createInfo = {};
	createInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
	createInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
	createInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
	createInfo.pfnUserCallback = debugCallback;
}

void setupDebugMessenger() 
{
	if (!gs_ValidationSupported) return;

	VkDebugUtilsMessengerCreateInfoEXT createInfo;
	populateDebugMessengerCreateInfo(createInfo);

	if (CreateDebugUtilsMessengerEXT(CDeviceManager::GetInstance(), &createInfo, nullptr, &gs_debugMessenger) != VK_SUCCESS)
	{
		throw std::runtime_error("failed to set up debug messenger!");
	}
}


struct QueueFamilyIndices 
{
	uint32_t graphicsFamily;
	uint32_t presentFamily;

	QueueFamilyIndices() { graphicsFamily = -1; presentFamily = -1; }

	bool IsComplete()
	{
		return graphicsFamily != 0xffffffff && presentFamily != 0xffffffff;
	}
};


struct SwapChainSupportDetails 
{
	VkSurfaceCapabilitiesKHR capabilities;
	std::vector<VkSurfaceFormatKHR> formats;
	std::vector<VkPresentModeKHR> presentModes;
};


bool checkValidationLayerSupport() 
{
	uint32_t layerCount;
	vkEnumerateInstanceLayerProperties(&layerCount, nullptr);

	std::vector<VkLayerProperties> availableLayers(layerCount);
	vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());

	for (const char* layerName : validationLayers) {
		bool layerFound = false;

		for (const auto& layerProperties : availableLayers) {
			if (strcmp(layerName, layerProperties.layerName) == 0) {
				layerFound = true;
				break;
			}
		}

		if (!layerFound) {
			return false;
		}
	}

	return true;
}


bool checkDeviceExtensionSupport(VkPhysicalDevice device, std::vector<const char*>& deviceExtensions)
{
	uint32_t extensionCount;
	vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);

	std::vector<VkExtensionProperties> availableExtensions(extensionCount);
	vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, availableExtensions.data());

	std::set<std::string> requiredExtensions(deviceExtensions.begin(), deviceExtensions.end());

	for (const auto& extension : availableExtensions) {
		requiredExtensions.erase(extension.extensionName);
	}

	return requiredExtensions.empty();
}


SwapChainSupportDetails querySwapChainSupport(VkPhysicalDevice device, VkSurfaceKHR surface)
{
	SwapChainSupportDetails details;

	VkResult res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device, surface, &details.capabilities);
	ASSERT(res == VK_SUCCESS);

	uint32_t formatCount;
	res = vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &formatCount, nullptr);
	ASSERT(res == VK_SUCCESS);

	if (formatCount != 0) 
	{
		details.formats.resize(formatCount);
		vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &formatCount, details.formats.data());
	}

	uint32_t presentModeCount;
	vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &presentModeCount, nullptr);

	if (presentModeCount != 0) 
	{
		details.presentModes.resize(presentModeCount);
		vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &presentModeCount, details.presentModes.data());
	}

	return details;
}


QueueFamilyIndices findQueueFamilies(VkPhysicalDevice device, VkSurfaceKHR surface)
{
	QueueFamilyIndices indices;

	uint32_t queueFamilyCount = 0U;
	vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, nullptr);

	std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
	vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, queueFamilies.data());

	int i = 0;
	for (const auto& queueFamily : queueFamilies)
	{
		if (queueFamily.queueCount > 0 && queueFamily.queueFlags & VK_QUEUE_GRAPHICS_BIT)
			indices.graphicsFamily = i;

		VkBool32 presentSupport = false;
		vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &presentSupport);

		if (queueFamily.queueCount > 0 && presentSupport)
			indices.presentFamily = i;		

		i++;
	}

	return indices;
}


VkSurfaceFormatKHR chooseSwapSurfaceFormat(const std::vector<VkSurfaceFormatKHR>& availableFormats) 
{
	for (const auto& availableFormat : availableFormats) 
	{
		if (availableFormat.format == VK_FORMAT_R8G8B8A8_UNORM && availableFormat.colorSpace == VK_COLORSPACE_SRGB_NONLINEAR_KHR)
			return availableFormat;
	}

	return availableFormats[0];
}


// In order of preference. VSync on prefers mailbox: no tearing and steadier pacing than FIFO in a window,
// but the frame rate is uncapped. VSync off prefers a mode that may tear; FIFO is the fallback both ways.
static const VkPresentModeKHR VSYNC_PRESENT_MODES[]    = { VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR };
static const VkPresentModeKHR NO_VSYNC_PRESENT_MODES[] = { VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR };


static const VkPresentModeKHR OVERRIDE_PRESENT_MODES[] = { VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR };


VkPresentModeKHR chooseSwapPresentMode(const std::vector<VkPresentModeKHR>& availablePresentModes, bool bVSync, int nOverride) 
{
	if (nOverride > 0 && std::find(availablePresentModes.begin(), availablePresentModes.end(), OVERRIDE_PRESENT_MODES[nOverride]) != availablePresentModes.end())
		return OVERRIDE_PRESENT_MODES[nOverride];

	const VkPresentModeKHR* pPreferredModes = bVSync ? VSYNC_PRESENT_MODES : NO_VSYNC_PRESENT_MODES;

	for (int i = 0; i < 2; i++)
	{
		for (const auto& availablePresentMode : availablePresentModes)
		{
			if (availablePresentMode == pPreferredModes[i])
				return availablePresentMode;
		}
	}

	return VK_PRESENT_MODE_FIFO_KHR;
}


VkExtent2D chooseSwapExtent(const VkSurfaceCapabilitiesKHR& capabilities) 
{
	if (capabilities.currentExtent.width != UINT32_MAX)
		return capabilities.currentExtent;
	
	else 
	{
		VkExtent2D actualExtent = { static_cast<uint32_t>(CDeviceManager::GetDeviceWidth()), static_cast<uint32_t>(CDeviceManager::GetDeviceHeight()) };

		actualExtent.width = MAX(capabilities.minImageExtent.width, MIN(capabilities.maxImageExtent.width, actualExtent.width));
		actualExtent.height = MAX(capabilities.minImageExtent.height, MIN(capabilities.maxImageExtent.height, actualExtent.height));

		return actualExtent;
	}
}


bool CreateInstance(VkInstance& instance)
{
	VkApplicationInfo appInfo = {};
	appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	appInfo.pApplicationName = "Fighting Potatoes";
	appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
	appInfo.pEngineName = "Untitled Engine";
	appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
	appInfo.apiVersion = VK_API_VERSION_1_3;

#ifdef _WIN32
	std::vector<const char*> instanceExtensions;

	uint32_t extensionCount;
	vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);

	std::vector<VkExtensionProperties> availableExtensions(extensionCount);
	vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, availableExtensions.data());

	// Some instance extensions exposed by recent loaders (e.g. on AMD/Vulkan
	// 1.3.296) are not yet known to the validation layer; enabling them
	// triggers a warning and can produce spurious validation noise. Skip the
	// known-noisy ones. If a curated required-extensions list is preferred
	// later, replace this filter with that.
	static const char* const kSkipInstanceExtensions[] = {
		"VK_KHR_surface_maintenance1",
	};

	for (const auto& extension : availableExtensions)
	{
		bool bSkip = false;
		for (const char* skip : kSkipInstanceExtensions)
		{
			if (strcmp(extension.extensionName, skip) == 0)
			{
				bSkip = true;
				break;
			}
		}
		if (!bSkip)
			instanceExtensions.push_back(extension.extensionName);
	}

	// Filtering may have dropped entries — use the post-filter size, not the
	// raw enumeration count.
	extensionCount = static_cast<uint32_t>(instanceExtensions.size());
	const char** extensions = instanceExtensions.data();
#else
	unsigned int extensionCount = 0U;
	const char** extensions;

	extensions = glfwGetRequiredInstanceExtensions(&extensionCount);
#endif

	VkInstanceCreateInfo createInfo = {};
	createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	createInfo.pApplicationInfo = &appInfo;
	createInfo.enabledExtensionCount = extensionCount;
	createInfo.ppEnabledExtensionNames = extensions;

#if _DEBUG
	gs_ValidationSupported = checkValidationLayerSupport();
	VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo{};
	// Opt into synchronization validation so the validator flags missing
	// pipeline barriers (WRITE_AFTER_WRITE etc.) — the kind of hazard NVIDIA
	// drivers serialize implicitly but AMD does not. Chained ahead of the
	// debug-messenger create-info so messages still flow through debugCallback.
	VkValidationFeatureEnableEXT enabledFeatures[] = {
		VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT,
	};
	VkValidationFeaturesEXT validationFeatures{};
	validationFeatures.sType                          = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT;
	validationFeatures.enabledValidationFeatureCount  = sizeof(enabledFeatures) / sizeof(enabledFeatures[0]);
	validationFeatures.pEnabledValidationFeatures     = enabledFeatures;
	if (gs_ValidationSupported)
	{
		createInfo.enabledLayerCount = static_cast<uint32_t>(validationLayers.size());
		createInfo.ppEnabledLayerNames = validationLayers.data();

		populateDebugMessengerCreateInfo(debugCreateInfo);
		validationFeatures.pNext = &debugCreateInfo;
		createInfo.pNext = &validationFeatures;
	}
	else
#endif
	{
		createInfo.enabledLayerCount = 0;

		createInfo.pNext = nullptr;
	}

	VkResult result = vkCreateInstance(&createInfo, nullptr, &instance);
	ASSERT(result == VK_SUCCESS);

	return (result == VK_SUCCESS);
}


bool SelectPhysicalDevice(VkInstance instance, VkPhysicalDevice& physicalDevice)
{
	unsigned int deviceCount = 0U;
	vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);

	if (deviceCount == 0)
		return false;

	std::vector<VkPhysicalDevice> devices(deviceCount);
	vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data());

	for (const auto& device : devices)
	{
		VkPhysicalDeviceProperties deviceProperties;
		vkGetPhysicalDeviceProperties(device, &deviceProperties);

		if (deviceProperties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
		{
			physicalDevice = device;
			break;
		}
	}

	if (physicalDevice == VK_NULL_HANDLE)
		physicalDevice = devices[0];

	VkPhysicalDeviceProperties deviceProperties;
	vkGetPhysicalDeviceProperties(physicalDevice, &deviceProperties);

	printf("Found GPU : %s\n", deviceProperties.deviceName);

	return true;
}


ETextureFormat	CDeviceManager::GetFramebufferFormat()
{
	return ConvertFormat(ms_SwapchainImageFormat);
}


bool CDeviceManager::CreateLogicalDevice(VkInstance instance, VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, VkDevice& device)
{
	QueueFamilyIndices indices = findQueueFamilies(physicalDevice, surface);

	std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
	std::set<uint32_t> uniqueQueueFamilies = { indices.graphicsFamily };

	ms_GraphicsQueueFamilyIndex = indices.graphicsFamily;

	for (uint32_t queueFamily : uniqueQueueFamilies) 
	{
		unsigned int numQueues = (queueFamily == indices.graphicsFamily ? CCommandListManager::EQueueType::e_NumQueues : 1);
		float* queuePriority = new float[numQueues];
		
		for (unsigned int i = 0; i < numQueues; i++)
			queuePriority[i] = 1.f;

		VkDeviceQueueCreateInfo queueCreateInfo = {};
		queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		queueCreateInfo.queueFamilyIndex = queueFamily;
		queueCreateInfo.queueCount = numQueues;
		queueCreateInfo.pQueuePriorities = queuePriority;
		queueCreateInfos.push_back(queueCreateInfo);
	}

	VkPhysicalDeviceFeatures deviceFeatures = {};
	deviceFeatures.samplerAnisotropy						= VK_TRUE;
	deviceFeatures.tessellationShader						= VK_TRUE;
	deviceFeatures.geometryShader							= VK_TRUE;
	deviceFeatures.shaderUniformBufferArrayDynamicIndexing	= VK_TRUE;
	deviceFeatures.shaderSampledImageArrayDynamicIndexing	= VK_TRUE;
	deviceFeatures.fragmentStoresAndAtomics					= VK_TRUE;
	deviceFeatures.depthClamp								= VK_TRUE;
	deviceFeatures.fillModeNonSolid							= VK_TRUE;
	deviceFeatures.wideLines								= VK_TRUE;
	deviceFeatures.imageCubeArray							= VK_TRUE;
	deviceFeatures.shaderStorageImageWriteWithoutFormat		= VK_TRUE;
	deviceFeatures.shaderInt64								= VK_TRUE;

	uint32_t count;
	vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, nullptr);

	std::vector<VkExtensionProperties> availableExtensions(count);
	vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &count, availableExtensions.data());

	std::vector<const char*> deviceExtensions;

	for (auto extension : availableExtensions)
		deviceExtensions.push_back(extension.extensionName);

	deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
	deviceExtensions.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
	deviceExtensions.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
	deviceExtensions.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
	deviceExtensions.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
	deviceExtensions.push_back(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME);
	deviceExtensions.push_back(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
	deviceExtensions.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
	deviceExtensions.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
	// Required because we attach VkPhysicalDeviceRobustness2FeaturesEXT to the
	// device-create pNext chain below; without this the validation layer
	// flags VUID-VkDeviceCreateInfo-pNext-pNext.
	deviceExtensions.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
	//deviceExtensions.push_back("VK_KHR_buffer_device_address");

	// The enumeration above plus the explicit pushes can produce duplicate
	// entries. Drivers usually tolerate this but Vulkan's spec doesn't
	// require it, and some validation layer revisions reject it.
	{
		std::set<std::string> seen;
		std::vector<const char*> deduped;
		deduped.reserve(deviceExtensions.size());
		for (const char* e : deviceExtensions)
		{
			if (seen.insert(e).second)
				deduped.push_back(e);
		}
		deviceExtensions.swap(deduped);
	}


	VkPhysicalDeviceCooperativeMatrixFeaturesKHR cooperativeMatrixFeatures = {};
	cooperativeMatrixFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
	cooperativeMatrixFeatures.cooperativeMatrix = VK_TRUE;
	//cooperativeMatrixFeatures.cooperativeMatrixRobustBufferAccess = VK_TRUE;

	VkPhysicalDeviceVulkan13Features vk13Features = {};
	vk13Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
	vk13Features.pNext = &cooperativeMatrixFeatures;
	vk13Features.dynamicRendering		= VK_TRUE;
	vk13Features.maintenance4			= VK_TRUE;

	VkPhysicalDeviceVulkan12Features vk12Features = {};
	vk12Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
	vk12Features.pNext = &vk13Features;
	vk12Features.bufferDeviceAddress			= VK_TRUE;
	vk12Features.hostQueryReset					= VK_TRUE;
	vk12Features.descriptorIndexing				= VK_TRUE;
	vk12Features.runtimeDescriptorArray			= VK_TRUE;
	vk12Features.vulkanMemoryModel				= VK_TRUE;
	vk12Features.vulkanMemoryModelDeviceScope	= VK_TRUE;
	vk12Features.shaderFloat16					= VK_TRUE;

	VkPhysicalDeviceRobustness2FeaturesEXT robustness{};
	robustness.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
	robustness.pNext = &vk12Features;
	robustness.nullDescriptor = VK_TRUE;

	VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlocked{};
	interlocked.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;
	interlocked.pNext = &robustness;
	interlocked.fragmentShaderPixelInterlock = VK_TRUE;
	interlocked.fragmentShaderSampleInterlock = VK_TRUE;
	interlocked.fragmentShaderShadingRateInterlock = VK_FALSE;

	VkPhysicalDeviceAccelerationStructureFeaturesKHR vkPhysicalDeviceAccelerationStructureFeatures = {};
	vkPhysicalDeviceAccelerationStructureFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
	vkPhysicalDeviceAccelerationStructureFeatures.pNext = &interlocked;
	vkPhysicalDeviceAccelerationStructureFeatures.accelerationStructure = VK_TRUE;
	vkPhysicalDeviceAccelerationStructureFeatures.accelerationStructureCaptureReplay = VK_FALSE;
	vkPhysicalDeviceAccelerationStructureFeatures.accelerationStructureHostCommands = VK_FALSE;
	vkPhysicalDeviceAccelerationStructureFeatures.accelerationStructureIndirectBuild = VK_FALSE;
	vkPhysicalDeviceAccelerationStructureFeatures.descriptorBindingAccelerationStructureUpdateAfterBind = VK_TRUE;

	VkPhysicalDeviceRayTracingPipelineFeaturesKHR vkPhysicalDeviceRayTracingPipelineFeatures = {};
	vkPhysicalDeviceRayTracingPipelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
	vkPhysicalDeviceRayTracingPipelineFeatures.pNext = &vkPhysicalDeviceAccelerationStructureFeatures;
	vkPhysicalDeviceRayTracingPipelineFeatures.rayTracingPipeline = VK_TRUE;
	vkPhysicalDeviceRayTracingPipelineFeatures.rayTracingPipelineShaderGroupHandleCaptureReplay = VK_FALSE;
	vkPhysicalDeviceRayTracingPipelineFeatures.rayTracingPipelineShaderGroupHandleCaptureReplayMixed = VK_FALSE;
	vkPhysicalDeviceRayTracingPipelineFeatures.rayTracingPipelineTraceRaysIndirect = VK_FALSE;
	vkPhysicalDeviceRayTracingPipelineFeatures.rayTraversalPrimitiveCulling = VK_FALSE;

	VkPhysicalDeviceFeatures2 deviceFeatures2 = {};
	deviceFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	deviceFeatures2.features = deviceFeatures;
	deviceFeatures2.pNext = &vkPhysicalDeviceRayTracingPipelineFeatures;

	VkDeviceCreateInfo createInfo = {};
	createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	createInfo.pNext = &deviceFeatures2;
	createInfo.pQueueCreateInfos = queueCreateInfos.data();
	createInfo.queueCreateInfoCount = static_cast<uint32_t>(queueCreateInfos.size());
	createInfo.enabledExtensionCount = static_cast<uint32_t>(deviceExtensions.size());
	createInfo.ppEnabledExtensionNames = deviceExtensions.data();

	VkResult res = vkCreateDevice(physicalDevice, &createInfo, nullptr, &device);
	ASSERT(res == VK_SUCCESS);

	for (size_t i = 0; i < queueCreateInfos.size(); i++)
	{
		delete[] queueCreateInfos[i].pQueuePriorities;
	}

	vkCmdBuildAccelerationStructuresKHR					= reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(vkGetDeviceProcAddr(device, "vkCmdBuildAccelerationStructuresKHR"));
	vkBuildAccelerationStructuresKHR					= reinterpret_cast<PFN_vkBuildAccelerationStructuresKHR>(vkGetDeviceProcAddr(device, "vkBuildAccelerationStructuresKHR"));
	vkCreateAccelerationStructureKHR					= reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(vkGetDeviceProcAddr(device, "vkCreateAccelerationStructureKHR"));
	vkDestroyAccelerationStructureKHR					= reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(vkGetDeviceProcAddr(device, "vkDestroyAccelerationStructureKHR"));
	vkGetAccelerationStructureBuildSizesKHR				= reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(vkGetDeviceProcAddr(device, "vkGetAccelerationStructureBuildSizesKHR"));
	vkGetAccelerationStructureDeviceAddressKHR			= reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(vkGetDeviceProcAddr(device, "vkGetAccelerationStructureDeviceAddressKHR"));
	vkCmdTraceRaysKHR									= reinterpret_cast<PFN_vkCmdTraceRaysKHR>(vkGetDeviceProcAddr(device, "vkCmdTraceRaysKHR"));
	vkGetRayTracingShaderGroupHandlesKHR				= reinterpret_cast<PFN_vkGetRayTracingShaderGroupHandlesKHR>(vkGetDeviceProcAddr(device, "vkGetRayTracingShaderGroupHandlesKHR"));
	vkCreateRayTracingPipelinesKHR						= reinterpret_cast<PFN_vkCreateRayTracingPipelinesKHR>(vkGetDeviceProcAddr(device, "vkCreateRayTracingPipelinesKHR"));
	vkCmdWriteAccelerationStructuresPropertiesKHR		= reinterpret_cast<PFN_vkCmdWriteAccelerationStructuresPropertiesKHR>(vkGetDeviceProcAddr(device, "vkCmdCopyAccelerationStructureKHR"));
	vkCmdCopyAccelerationStructureKHR					= reinterpret_cast<PFN_vkCmdCopyAccelerationStructureKHR>(vkGetDeviceProcAddr(device, "vkCmdCopyAccelerationStructureKHR"));
	vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR	= reinterpret_cast<PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR"));

	CRTX::ms_Properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
	CRTX::ms_Properties.pNext = nullptr;

	VkPhysicalDeviceProperties2 prop2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
	prop2.pNext = &CRTX::ms_Properties;
	vkGetPhysicalDeviceProperties2(physicalDevice, &prop2);

	vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(physicalDevice, &count, NULL);

	VkCooperativeMatrixPropertiesKHR* ptr = new VkCooperativeMatrixPropertiesKHR[count]();

	for (uint32_t i = 0; i < count; i++)
	{
		ptr[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
		// pNext must be NULL for every entry. The previous ternary set the
		// last entry's pNext to (ptr + 1), pointing past the array.
		ptr[i].pNext = NULL;
	}

	vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(physicalDevice, &count, ptr);

	return (res == VK_SUCCESS);
}


bool CDeviceManager::CreateSwapchain(VkPhysicalDevice physicalDevice)
{
	SwapChainSupportDetails swapChainSupport = querySwapChainSupport(physicalDevice, ms_pSurface);

	VkSurfaceFormatKHR surfaceFormat = chooseSwapSurfaceFormat(swapChainSupport.formats);
	g_bSwapchainVSync = gs_bVSync;
	g_nSwapchainPresentModeOverride = gs_nPresentModeOverride;
	g_nSwapchainImagesOverride = gs_nSwapchainImagesOverride;

	VkPresentModeKHR presentMode = chooseSwapPresentMode(swapChainSupport.presentModes, g_bSwapchainVSync, g_nSwapchainPresentModeOverride);
	g_SwapchainPresentMode = presentMode;
	VkExtent2D extent = chooseSwapExtent(swapChainSupport.capabilities);

	ms_nWidth = extent.width;
	ms_nHeight = extent.height;

	uint32_t imageCount = g_nSwapchainImagesOverride > 0 ? MAX((uint32_t)g_nSwapchainImagesOverride, swapChainSupport.capabilities.minImageCount) : ms_FrameCount;

	if (swapChainSupport.capabilities.maxImageCount > 0 && imageCount > swapChainSupport.capabilities.maxImageCount) 
	{
		imageCount = swapChainSupport.capabilities.maxImageCount;
	}

	VkSwapchainCreateInfoKHR createInfo = {};
	createInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	createInfo.surface = ms_pSurface;
	createInfo.minImageCount = imageCount;
	createInfo.imageFormat = surfaceFormat.format;
	createInfo.imageColorSpace = surfaceFormat.colorSpace;
	createInfo.imageExtent = extent;
	createInfo.imageArrayLayers = 1;
	createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

	QueueFamilyIndices indices = findQueueFamilies(physicalDevice, ms_pSurface);
	uint32_t queueFamilyIndices[] = { indices.graphicsFamily, indices.presentFamily };

	if (indices.graphicsFamily != indices.presentFamily) 
	{
		createInfo.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
		createInfo.queueFamilyIndexCount = 2;
		createInfo.pQueueFamilyIndices = queueFamilyIndices;
	}
	else 
	{
		createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
		createInfo.queueFamilyIndexCount = 0; // Optional
		createInfo.pQueueFamilyIndices = nullptr; // Optional
	}

	createInfo.preTransform = swapChainSupport.capabilities.currentTransform;
	createInfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	createInfo.presentMode = presentMode;
	createInfo.clipped = VK_TRUE;
	createInfo.oldSwapchain = VK_NULL_HANDLE;

	ms_SwapchainImageFormat = surfaceFormat.format;
	ms_SwapchainImageExtent = extent;

	VkResult res = vkCreateSwapchainKHR(ms_pDevice, &createInfo, nullptr, &ms_pSwapchain);
	ASSERT(res == VK_SUCCESS);

	vkGetSwapchainImagesKHR(ms_pDevice, ms_pSwapchain, &imageCount, nullptr);
	ms_SwapchainImages.resize(imageCount);
	vkGetSwapchainImagesKHR(ms_pDevice, ms_pSwapchain, &imageCount, ms_SwapchainImages.data());

	CreateImageViews();

	return (res == VK_SUCCESS);
}


bool CDeviceManager::CreateImageViews()
{
	ms_SwapchainImageViews.resize(ms_SwapchainImages.size());

	for (size_t i = 0; i < ms_SwapchainImages.size(); i++)
	{
		VkImageViewCreateInfo createInfo = {};
		createInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		createInfo.image = ms_SwapchainImages[i];
		createInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		createInfo.format = ms_SwapchainImageFormat;

		createInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
		createInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
		createInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
		createInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;

		createInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		createInfo.subresourceRange.baseMipLevel = 0;
		createInfo.subresourceRange.levelCount = 1;
		createInfo.subresourceRange.baseArrayLayer = 0;
		createInfo.subresourceRange.layerCount = 1;

		if (vkCreateImageView(ms_pDevice, &createInfo, nullptr, &ms_SwapchainImageViews[i]) != VK_SUCCESS)
			return false;
	}

	return true;
}


// Per swapchain image, so they are rebuilt with the swapchain.
void createImageSemaphores(size_t imageCount)
{
	VkSemaphoreCreateInfo semaphoreInfo{};
	semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

	g_imageAcquireSemaphores.resize(imageCount, VK_NULL_HANDLE);
	g_renderCompleteSemaphores.resize(imageCount, VK_NULL_HANDLE);

	for (size_t i = 0; i < imageCount; ++i)
	{
		VkResult res = vkCreateSemaphore(CDeviceManager::GetDevice(), &semaphoreInfo, nullptr, &g_imageAcquireSemaphores[i]);
		ASSERT(res == VK_SUCCESS);

		res = vkCreateSemaphore(CDeviceManager::GetDevice(), &semaphoreInfo, nullptr, &g_renderCompleteSemaphores[i]);
		ASSERT(res == VK_SUCCESS);
	}

	// One extra acquire semaphore for the swap trick (vkAcquireNextImageKHR
	// needs an unsignaled semaphore as input before it returns the image
	// index, so we always keep one "spare" outside the per-image pool).
	VkResult res = vkCreateSemaphore(CDeviceManager::GetDevice(), &semaphoreInfo, nullptr, &g_spareAcquireSemaphore);
	ASSERT(res == VK_SUCCESS);
}


void destroyImageSemaphores()
{
	for (VkSemaphore s : g_imageAcquireSemaphores)
		vkDestroySemaphore(CDeviceManager::GetDevice(), s, nullptr);
	g_imageAcquireSemaphores.clear();

	for (VkSemaphore s : g_renderCompleteSemaphores)
		vkDestroySemaphore(CDeviceManager::GetDevice(), s, nullptr);
	g_renderCompleteSemaphores.clear();

	if (g_spareAcquireSemaphore != VK_NULL_HANDLE)
	{
		vkDestroySemaphore(CDeviceManager::GetDevice(), g_spareAcquireSemaphore, nullptr);
		g_spareAcquireSemaphore = VK_NULL_HANDLE;
	}
}


// Per frame in flight; they outlive swapchain rebuilds.
void createFrameFences()
{
	VkFenceCreateInfo fenceInfo{};
	fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

	for (unsigned int i = 0; i < CDeviceManager::ms_FrameCount; i++)
	{
		VkResult res = vkCreateFence(CDeviceManager::GetDevice(), &fenceInfo, nullptr, &g_inFlightFences[i]);
		ASSERT(res == VK_SUCCESS);

		g_FirstFrame[i] = true;
	}
}



void CDeviceManager::CreateDevice()
{
	if (!CreateInstance(ms_pInstance))
	{
		ASSERT_MSG(0, "ERROR: could not init Vulkan");
		return;
	}

#if _DEBUG
	setupDebugMessenger();
#endif

	ms_pPhysicalDevice = VK_NULL_HANDLE;

	if (!SelectPhysicalDevice(ms_pInstance, ms_pPhysicalDevice))
	{
		ASSERT_MSG(0, "Error : could not find a GPU with Vulkan support");
		return;
	}

#ifdef _WIN32
	VkWin32SurfaceCreateInfoKHR surfCreateInfo{};
	surfCreateInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
	surfCreateInfo.hinstance = g_hInstance;
	surfCreateInfo.hwnd = (HWND)CWindow::GetMainWindow()->GetHandle();

	VkResult res = vkCreateWin32SurfaceKHR(CDeviceManager::GetInstance(), &surfCreateInfo, nullptr, &ms_pSurface);
#else
	VkResult res = glfwCreateWindowSurface(CDeviceManager::GetInstance(), (GLFWwindow*)(CWindow::GetMainWindow()->GetHandle()), nullptr, &ms_pSurface);
#endif
	ASSERT_MSG(res == VK_SUCCESS, "ERROR : Failed to create window surface");

	if (!CreateLogicalDevice(ms_pInstance, ms_pPhysicalDevice, ms_pSurface, ms_pDevice))
	{
		ASSERT_MSG(0, "Error : failed to create device");
		return;
	}

	if (!CreateSwapchain(ms_pPhysicalDevice))
	{
		ASSERT_MSG(0, "Error : failed to create swapchain");
		return;
	}

	// Sized to actual swapchain image count, not ms_FrameCount.
	uint32_t actualImageCount = 0;
	vkGetSwapchainImagesKHR(ms_pDevice, ms_pSwapchain, &actualImageCount, nullptr);
	createImageSemaphores(actualImageCount);
	createFrameFences();

	CResourceManager::Init();
	CRenderWorkerThread::Init(1);
	CPipelineManager::Init();
	CFrameBlueprint::Init();

	VkCommandBuffer cmdBuffer = (VkCommandBuffer)CCommandListManager::BeginOneTimeCommandList();

	for (size_t i = 0; i < ms_SwapchainImages.size(); i++)
	{
		VkImageMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

		barrier.image = ms_SwapchainImages[i];
		barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		barrier.subresourceRange.baseMipLevel = 0;
		barrier.subresourceRange.levelCount = 1;
		barrier.subresourceRange.baseArrayLayer = 0;
		barrier.subresourceRange.layerCount = 1;

		barrier.srcAccessMask = 0;
		barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;

		vkCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
	}

	CCommandListManager::EndOneTimeCommandList(cmdBuffer);
}


void CDeviceManager::FlushGPU()
{
	vkDeviceWaitIdle(ms_pDevice);
}


void CDeviceManager::DestroyDevice()
{
	CPipelineManager::Terminate();
	CRenderWorkerThread::Terminate();
	CResourceManager::Terminate();	
	CCommandListManager::Terminate();

	destroyImageSemaphores();

	for (unsigned int i = 0; i < CDeviceManager::ms_FrameCount; i++)
	{
		vkDestroyFence(ms_pDevice, g_inFlightFences[i], nullptr);
	}

	DestroySwapchain();
	vkDestroySurfaceKHR(ms_pInstance, ms_pSurface, nullptr);
	vkDestroyDevice(ms_pDevice, nullptr);

#if _DEBUG
	if (gs_ValidationSupported)
		DestroyDebugUtilsMessengerEXT(ms_pInstance, gs_debugMessenger, nullptr);
#endif

	vkDestroyInstance(ms_pInstance, nullptr);
}



const char* CDeviceManager::GetPresentModeName()
{
	switch (g_SwapchainPresentMode)
	{
	case VK_PRESENT_MODE_FIFO_KHR:         return "FIFO";
	case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO relaxed";
	case VK_PRESENT_MODE_MAILBOX_KHR:      return "Mailbox";
	case VK_PRESENT_MODE_IMMEDIATE_KHR:    return "Immediate";
	default:                               return "Other";
	}
}


unsigned int CDeviceManager::GetSwapchainImageCount()
{
	return static_cast<unsigned int>(ms_SwapchainImages.size());
}


void CDeviceManager::DestroySwapchain()
{
	for (auto imageView : ms_SwapchainImageViews)
		vkDestroyImageView(ms_pDevice, imageView, nullptr);
	ms_SwapchainImageViews.clear();
	ms_SwapchainImages.clear();

	vkDestroySwapchainKHR(ms_pDevice, ms_pSwapchain, nullptr);
	ms_pSwapchain = VK_NULL_HANDLE;
}


// Same surface, size and format, new present mode. Render passes look the image view up every frame,
// so only the swapchain, its views and the per-image semaphores need rebuilding; frame fences are kept.
void CDeviceManager::RecreateSwapchain()
{
	vkDeviceWaitIdle(ms_pDevice);

	destroyImageSemaphores();
	DestroySwapchain();

	CreateSwapchain(ms_pPhysicalDevice);
	createImageSemaphores(ms_SwapchainImages.size());
}


void CDeviceManager::InitFrame()
{
	VkResult res;

	if (gs_bVSync != g_bSwapchainVSync || gs_nPresentModeOverride != g_nSwapchainPresentModeOverride || gs_nSwapchainImagesOverride != g_nSwapchainImagesOverride)
		RecreateSwapchain();

	if (!g_FirstFrame[ms_FrameIndex])
	{
		CTimerManager::GetCPUTimer("Fence wait")->Start();
		res = vkWaitForFences(ms_pDevice, 1, &g_inFlightFences[ms_FrameIndex], VK_TRUE, UINT64_MAX);
		CTimerManager::GetCPUTimer("Fence wait")->Stop();
		ASSERT(res == VK_SUCCESS);
	}

	g_FirstFrame[ms_FrameIndex] = false;
	res = vkResetFences(ms_pDevice, 1, &g_inFlightFences[ms_FrameIndex]);
	ASSERT(res == VK_SUCCESS);

	uint32_t index = 0;
	// Acquire signals the spare semaphore. After we know the image, we swap
	// it into the per-image slot — this gives validation an unambiguous
	// "imageAcquire[I] was signaled by the acquire that returned I" chain.
	CTimerManager::GetCPUTimer("Image acquire")->Start();
	res = vkAcquireNextImageKHR(CDeviceManager::GetDevice(), ms_pSwapchain, UINT64_MAX, g_spareAcquireSemaphore, VK_NULL_HANDLE, &index);
	CTimerManager::GetCPUTimer("Image acquire")->Stop();
	ASSERT(res == VK_SUCCESS);

	ms_SwapchainImageIndex = index;

	// Swap: g_imageAcquireSemaphores[index] becomes the freshly-signaled one
	// (waited by the FIRST rendering submit on the direct queue this frame).
	// The previously-associated semaphore for this image becomes the new
	// spare, ready for the next acquire.
	std::swap(g_spareAcquireSemaphore, g_imageAcquireSemaphores[index]);

	// Wire all per-frame queue sync onto the actual command-list submits
	// instead of carrying it via empty pre/post-frame submits:
	//   - The next rendering submit's color-attachment work waits on the
	//     image-acquire semaphore (gates the swapchain image barrier).
	//   - The last rendering submit signals renderComplete (waited by the
	//     present) and signals the in-flight fence (CPU side: lets us reuse
	//     the per-frame command allocator after the GPU is done).
	// CCommandListManager::ExecuteCommandLists folds these into the right
	// VkSubmitInfo when LaunchDeferredKickoffs runs.
	CCommandListManager::AttachQueueWait  (CCommandListManager::e_Queue_Direct,
	                                       g_imageAcquireSemaphores[ms_SwapchainImageIndex],
	                                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
	CCommandListManager::AttachQueueSignal(CCommandListManager::e_Queue_Direct,
	                                       g_renderCompleteSemaphores[ms_SwapchainImageIndex]);
	CCommandListManager::AttachQueueFence (CCommandListManager::e_Queue_Direct,
	                                       g_inFlightFences[ms_FrameIndex]);
}



void CDeviceManager::DrawInstanced(int nVertexOffset, int nVertexCount, int nInstanceOffset, int nInstanceCount)
{
	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();
	CPipelineManager::SPipeline* pipeline = CPipelineManager::GetPipelineState(pRenderPass->GetPipeline());

	VkDescriptorSet descriptorSet = (VkDescriptorSet)(pipeline->m_pDescriptorSets[CDeviceManager::GetFrameIndex()][pipeline->m_nCurrentVersion]);
	std::vector<unsigned int>& dynamicOffsets = pipeline->m_nDynamicOffsets;

	if (descriptorSet != nullptr)
		vkCmdBindDescriptorSets(pCmdBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipelineLayout)pipeline->m_pRootSignature, 0, 1, &descriptorSet, (uint32_t)dynamicOffsets.size(), dynamicOffsets.data());

	vkCmdDraw(pCmdBuffer, nVertexCount, nInstanceCount, nVertexOffset, nInstanceOffset);

	pipeline->m_bVersionNumUpToDate = false;
}



void CDeviceManager::RayTrace(unsigned int nSizeX, unsigned int nSizeY, unsigned int nSizeZ)
{
	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();
	CPipelineManager::SPipeline* pipeline = CPipelineManager::GetPipelineState(pRenderPass->GetPipeline());

	VkDescriptorSet descriptorSet = (VkDescriptorSet)(pipeline->m_pDescriptorSets[CDeviceManager::GetFrameIndex()][pipeline->m_nCurrentVersion]);
	std::vector<unsigned int>& dynamicOffsets = pipeline->m_nDynamicOffsets;

	if (descriptorSet != nullptr)
		vkCmdBindDescriptorSets(pCmdBuffer, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, (VkPipelineLayout)pipeline->m_pRootSignature, 0, 1, &descriptorSet, (uint32_t)dynamicOffsets.size(), dynamicOffsets.data());

	CDeviceManager::vkCmdTraceRaysKHR(pCmdBuffer, &pipeline->m_rgenRegion, &pipeline->m_missRegion, &pipeline->m_hitRegion, &pipeline->m_callRegion, nSizeX, nSizeY, nSizeZ);

	pipeline->m_bVersionNumUpToDate = false;
}


void CDeviceManager::SetStreams(std::vector<SStream>& streams)
{
	std::vector<VkBuffer>		buffers(streams.size());
	std::vector<VkDeviceSize>	offsets(streams.size());

	std::vector<SStream>::iterator it;
	for (it = streams.begin(); it < streams.end(); it++)
	{
		buffers[it->m_nSlot] = reinterpret_cast<VkBuffer>(CResourceManager::GetBufferHandle(it->m_nBufferId));
		offsets[it->m_nSlot] = CResourceManager::GetBufferOffset(it->m_nBufferId) + it->m_nOffset;
	}

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	vkCmdBindVertexBuffers(pCmdBuffer, 0, static_cast<uint32_t>(streams.size()), buffers.data(), offsets.data());
}


void CDeviceManager::BindIndexBuffer(unsigned int bufferId)
{
	VkBuffer buffer		= reinterpret_cast<VkBuffer>(CResourceManager::GetBufferHandle(bufferId));
	VkDeviceSize offset = CResourceManager::GetBufferOffset(bufferId);

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	vkCmdBindIndexBuffer(pCmdBuffer, buffer, offset, VK_INDEX_TYPE_UINT32);
}


void CDeviceManager::DrawInstancedIndexed(int nIndexOffset, int nIndexCount, int nVertexOffset, int nInstanceOffset, int nInstanceCount)
{
	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();
	CPipelineManager::SPipeline* pipeline = CPipelineManager::GetPipelineState(pRenderPass->GetPipeline());

	VkDescriptorSet descriptorSet = (VkDescriptorSet)(pipeline->m_pDescriptorSets[CDeviceManager::GetFrameIndex()][pipeline->m_nCurrentVersion]);
	std::vector<unsigned int>& dynamicOffsets = pipeline->m_nDynamicOffsets;

	if (descriptorSet != nullptr)
		vkCmdBindDescriptorSets(pCmdBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipelineLayout)pipeline->m_pRootSignature, 0, 1, &descriptorSet, (uint32_t)dynamicOffsets.size(), dynamicOffsets.data());

	vkCmdDrawIndexed(pCmdBuffer, nIndexCount, nInstanceCount, nIndexOffset, nVertexOffset, nInstanceOffset);

	pipeline->m_bVersionNumUpToDate = false;
}


void CDeviceManager::Dispatch(unsigned int nThreadsX, unsigned int nThreadsY, unsigned int nThreadsZ)
{
	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();
	CPipelineManager::SPipeline* pipeline = CPipelineManager::GetPipelineState(pRenderPass->GetPipeline());

	VkDescriptorSet descriptorSet = (VkDescriptorSet)(pipeline->m_pDescriptorSets[CDeviceManager::GetFrameIndex()][pipeline->m_nCurrentVersion]);
	std::vector<unsigned int>& dynamicOffsets = pipeline->m_nDynamicOffsets;

	if (descriptorSet != nullptr)
		vkCmdBindDescriptorSets(pCmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)pipeline->m_pRootSignature, 0, 1, &descriptorSet, (uint32_t)dynamicOffsets.size(), dynamicOffsets.data());

	vkCmdDispatch(pCmdBuffer, nThreadsX, nThreadsY, nThreadsZ);

	pipeline->m_bVersionNumUpToDate = false;
}


void CDeviceManager::DispatchIndirect(BufferId argsBuffer, size_t offset)
{
	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();
	CPipelineManager::SPipeline* pipeline = CPipelineManager::GetPipelineState(pRenderPass->GetPipeline());

	VkDescriptorSet descriptorSet = (VkDescriptorSet)(pipeline->m_pDescriptorSets[CDeviceManager::GetFrameIndex()][pipeline->m_nCurrentVersion]);
	std::vector<unsigned int>& dynamicOffsets = pipeline->m_nDynamicOffsets;

	if (descriptorSet != nullptr)
		vkCmdBindDescriptorSets(pCmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipelineLayout)pipeline->m_pRootSignature, 0, 1, &descriptorSet, (uint32_t)dynamicOffsets.size(), dynamicOffsets.data());

	vkCmdDispatchIndirect(pCmdBuffer, (VkBuffer)CResourceManager::GetBufferHandle(argsBuffer), offset);

	pipeline->m_bVersionNumUpToDate = false;
}


void CDeviceManager::ClearDepth(float Z, unsigned int nSlice)
{
	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();

	ASSERT(pRenderPass->m_nDepthStencilID != INVALIDHANDLE);

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	VkClearAttachment attachment{};
	attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	attachment.clearValue.depthStencil = { Z, 0 };
	
	VkClearRect rect{};
	rect.rect = { {0, 0}, {CTextureInterface::GetTextureWidth(pRenderPass->m_nDepthStencilID),CTextureInterface::GetTextureHeight(pRenderPass->m_nDepthStencilID)} };
	rect.baseArrayLayer = nSlice;
	rect.layerCount = 1;

	vkCmdClearAttachments(pCmdBuffer, 1, &attachment, 1, &rect);
}


void CDeviceManager::ClearDepth(std::vector<unsigned int>& slices, float Z)
{
	if (slices.size() == 0)
		return;

	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();

	ASSERT(pRenderPass->m_nDepthStencilID != INVALIDHANDLE);

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	VkClearAttachment attachment{};
	attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	attachment.clearValue.depthStencil = { Z, 0 };
	
	unsigned int numSlices = static_cast<unsigned int>(slices.size());

	std::vector<VkClearRect> rect(numSlices);

	for (unsigned int i = 0; i < numSlices; i++)
	{
		rect[i].rect = { {0, 0}, {CTextureInterface::GetTextureWidth(pRenderPass->m_nDepthStencilID),CTextureInterface::GetTextureHeight(pRenderPass->m_nDepthStencilID)} };
		rect[i].baseArrayLayer = slices[i];
		rect[i].layerCount = 1;
	}

	vkCmdClearAttachments(pCmdBuffer, 1, &attachment, numSlices, rect.data());
}




void CDeviceManager::ClearStencil(unsigned int stencil, unsigned int nSlice)
{
	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();

	ASSERT(pRenderPass->m_nDepthStencilID != INVALIDHANDLE);

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	VkClearAttachment attachment{};
	attachment.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
	attachment.clearValue.depthStencil = { 1.f, stencil };
	
	VkClearRect rect{};
	rect.rect = { {0, 0}, {CTextureInterface::GetTextureWidth(pRenderPass->m_nDepthStencilID),CTextureInterface::GetTextureHeight(pRenderPass->m_nDepthStencilID)} };
	rect.baseArrayLayer = nSlice;
	rect.layerCount = 1;

	vkCmdClearAttachments(pCmdBuffer, 1, &attachment, 1, &rect);
}


void CDeviceManager::ClearStencil(std::vector<unsigned int>& slices, unsigned int stencil)
{
	if (slices.size() == 0)
		return;

	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();

	ASSERT(pRenderPass->m_nDepthStencilID != INVALIDHANDLE);

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	VkClearAttachment attachment{};
	attachment.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
	attachment.clearValue.depthStencil = { 1.f, stencil };
	
	unsigned int numSlices = static_cast<unsigned int>(slices.size());

	std::vector<VkClearRect> rect(numSlices);

	for (unsigned int i = 0; i < numSlices; i++)
	{
		rect[i].rect = { {0, 0}, {CTextureInterface::GetTextureWidth(pRenderPass->m_nDepthStencilID),CTextureInterface::GetTextureHeight(pRenderPass->m_nDepthStencilID)} };
		rect[i].baseArrayLayer = slices[i];
		rect[i].layerCount = 1;
	}

	vkCmdClearAttachments(pCmdBuffer, 1, &attachment, numSlices, rect.data());
}




void CDeviceManager::ClearDepthStencil(float Z, unsigned int stencil, unsigned int nSlice)
{
	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();

	ASSERT(pRenderPass->m_nDepthStencilID != INVALIDHANDLE);

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	VkClearAttachment attachment{};
	attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	attachment.clearValue.depthStencil = { Z, stencil };
	
	VkClearRect rect{};
	rect.rect = { {0, 0}, {CTextureInterface::GetTextureWidth(pRenderPass->m_nDepthStencilID),CTextureInterface::GetTextureHeight(pRenderPass->m_nDepthStencilID)} };
	rect.baseArrayLayer = nSlice;
	rect.layerCount = 1;

	vkCmdClearAttachments(pCmdBuffer, 1, &attachment, 1, &rect);
}


void CDeviceManager::ClearDepthStencil(std::vector<unsigned int>& slices, float Z, unsigned int stencil)
{
	if (slices.size() == 0)
		return;

	CRenderPass* pRenderPass = CFrameBlueprint::GetRunningRenderPass();

	ASSERT(pRenderPass->m_nDepthStencilID != INVALIDHANDLE);

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	VkClearAttachment attachment{};
	attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	attachment.clearValue.depthStencil = { Z, stencil };
	
	unsigned int numSlices = static_cast<unsigned int>(slices.size());

	std::vector<VkClearRect> rect(numSlices);

	for (unsigned int i = 0; i < numSlices; i++)
	{
		rect[i].rect = { {0, 0}, {CTextureInterface::GetTextureWidth(pRenderPass->m_nDepthStencilID),CTextureInterface::GetTextureHeight(pRenderPass->m_nDepthStencilID)} };
		rect[i].baseArrayLayer = slices[i];
		rect[i].layerCount = 1;
	}

	vkCmdClearAttachments(pCmdBuffer, 1, &attachment, numSlices, rect.data());
}



void CDeviceManager::PrepareToFlip(void* cmdBuffer)
{
	VkImageMemoryBarrier barrier{};
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

	barrier.image = ms_SwapchainImages[ms_SwapchainImageIndex];
	barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier.subresourceRange.baseMipLevel = 0;
	barrier.subresourceRange.levelCount = 1;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount = 1;

	// Swapchain was written as a color attachment (Final_Copy + Imgui), not via
	// shader storage. Source stage/access must reference COLOR_ATTACHMENT_OUTPUT
	// so the present-time transition actually waits for the writes to flush.
	// The previous (FRAGMENT_SHADER + SHADER_WRITE) values were a no-op against
	// color writes — NVIDIA serialized implicitly, AMD did not, producing the
	// per-frame Imgui flicker.
	barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	barrier.dstAccessMask = 0;	// present is reached via the renderingFinished semaphore, not an in-submit access

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(cmdBuffer);

	if (pCmdBuffer == nullptr)
		pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	vkCmdPipelineBarrier(pCmdBuffer,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
		0, 0, nullptr, 0, nullptr, 1, &barrier);

	CTimerManager::GetGPUTimer("GPU Frame")->Stop();
}



void CDeviceManager::PrepareToDraw()
{
	VkImageMemoryBarrier barrier{};
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	// oldLayout = UNDEFINED tells the driver (and sync validation) that we
	// don't need to preserve the prior present's contents — Final_Copy will
	// fully overwrite the image. This is the canonical first-use-per-frame
	// pattern for swapchain images and removes the implicit RAW dependency
	// against vkQueuePresentKHR's "PRESENT_PRESENTED" synthetic write that
	// was causing the WRITE_AFTER_PRESENT validator hazards.
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

	barrier.image = ms_SwapchainImages[ms_SwapchainImageIndex];
	barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier.subresourceRange.baseMipLevel = 0;
	barrier.subresourceRange.levelCount = 1;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount = 1;

	// Cross-submit execution sync (the present must complete before this
	// transition) is provided by the image-available semaphore wait in
	// FlipScreen's vkQueueSubmit, whose waitDstStageMask is
	// COLOR_ATTACHMENT_OUTPUT_BIT. The semaphore only blocks work at stages
	// AT or AFTER that stage — so to keep the layout transition inside the
	// semaphore-gated region, both barrier stages must be
	// COLOR_ATTACHMENT_OUTPUT_BIT. Using TOP_OF_PIPE on the source side puts
	// the transition's source scope before the wait point, which the validator
	// (and AMD) flag as WRITE_AFTER_PRESENT.
	barrier.srcAccessMask = 0;
	barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

	VkCommandBuffer pCmdBuffer = reinterpret_cast<VkCommandBuffer>(CCommandListManager::GetCurrentThreadCommandListPtr());

	vkCmdPipelineBarrier(pCmdBuffer,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		0, 0, nullptr, 0, nullptr, 1, &barrier);

	CTimerManager::ResetGPUTimers();

	CTimerManager::GetGPUTimer("GPU Frame")->Start();
}



void CDeviceManager::FlipScreen()
{
	// Drain any per-queue sync still pending after LaunchDeferredKickoffs —
	// normally a no-op (the kickoff's first/last submits absorbed it), but if
	// a frame produced no rendering work the pending wait/signal/fence still
	// need to fire (otherwise the present would deadlock on an unsignaled
	// semaphore and the next acquire would block on an unreset fence).
	CCommandListManager::FlushPendingSync(CCommandListManager::e_Queue_Direct);

	// Tag the just-submitted frame's vertex/index buffer with its own fence so
	// the next time CPacketBuilder cycles back to that buffer, it can wait
	// for this submit's GPU work to finish before remapping. Decouples the
	// CPU/GPU buffer-cycle sync from the swap-chain fence cycle (which is
	// keyed by ms_FrameCount, typically 2).
	CPacketBuilder::NotifyRenderSubmitted();

	VkSemaphore presentWaitSemaphores[] = { g_renderCompleteSemaphores[ms_SwapchainImageIndex] };

	VkPresentInfoKHR presentInfo{};
	presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;

	presentInfo.waitSemaphoreCount = 1;
	presentInfo.pWaitSemaphores = presentWaitSemaphores;

	VkSwapchainKHR swapChains[] = { ms_pSwapchain };
	presentInfo.swapchainCount	= 1;
	presentInfo.pSwapchains		= swapChains;
	presentInfo.pImageIndices	= &ms_SwapchainImageIndex;
	presentInfo.pResults		= nullptr;

	vkQueuePresentKHR((VkQueue)CCommandListManager::GetCommandQueuePtr(CCommandListManager::e_Queue_Direct), &presentInfo);

	ms_FrameIndex = (ms_FrameIndex + 1) % ms_FrameCount;
}


void CDeviceManager::ResetViewport()
{
	gs_ActiveViewport[0] = gs_ActiveViewport[1] = gs_ActiveViewport[2] = gs_ActiveViewport[3] = 0;
}


void CDeviceManager::SetViewport(unsigned int xstart, unsigned int ystart, unsigned int xend, unsigned int yend)
{
	if (xstart != gs_ActiveViewport[0] || ystart != gs_ActiveViewport[1] || xend != gs_ActiveViewport[2] || yend != gs_ActiveViewport[3])
	{
		VkCommandBuffer cmd = (VkCommandBuffer)CCommandListManager::GetCurrentThreadCommandListPtr();

		VkViewport viewport = { 1.f * xstart, 1.f * yend, 1.f * xend - xstart, 1.f * ystart - yend, 0.f, 1.f };

		VkRect2D scissor = { {(int)xstart, (int)ystart}, {xend - xstart, yend - ystart} };

		vkCmdSetScissor(cmd, 0, 1, &scissor);
		vkCmdSetViewport(cmd, 0, 1, &viewport);

		gs_ActiveViewport[0] = xstart;
		gs_ActiveViewport[1] = ystart;
		gs_ActiveViewport[2] = xend;
		gs_ActiveViewport[3] = yend;
	}
}


unsigned int CDeviceManager::GetViewportWidth()
{
	return gs_ActiveViewport[2] - gs_ActiveViewport[0];
}


unsigned int CDeviceManager::GetViewportHeight()
{
	return gs_ActiveViewport[3] - gs_ActiveViewport[1];
}

