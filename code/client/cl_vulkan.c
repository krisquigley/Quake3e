/*
===========================================================================
This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
// cl_vulkan.c -- whether Vulkan can start here, asked before the renderer is
// chosen (#317)

#include "client.h"

#ifdef USE_VULKAN_API
#include "../renderercommon/vk_portability.h"

/*
==================
CL_VulkanCanStart

The Vulkan renderer ends the engine at its first failure, so CL_InitRef asks
this first: whether the platform has a Vulkan library (VKimp_LoadLibrary),
whether it makes a bare instance, and whether that instance lists a device.
Each step that fails prints why. A later failure, in the device or the
window's surface, still ends the engine, as before. It runs whenever the
renderer starts with Vulkan chosen, which is at each renderer restart
(vid_restart, snd_restart), not only at start-up, and costs one instance
made and destroyed each time.
==================
*/
qboolean CL_VulkanCanStart( void )
{
	PFN_vkEnumerateInstanceExtensionProperties enumerateExtensions;
	PFN_vkCreateInstance createInstance;
	PFN_vkDestroyInstance destroyInstance;
	PFN_vkEnumeratePhysicalDevices enumerateDevices;
	VkExtensionProperties *extensions = NULL;
	VkInstanceCreateInfo desc;
	VkInstance instance;
	const char *enabled[1];
	uint32_t i, count = 0, devices = 0;
	VkResult res;

	if ( !VKimp_LoadLibrary() )
		return qfalse;

	enumerateExtensions = (PFN_vkEnumerateInstanceExtensionProperties) VK_GetInstanceProcAddr( VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties" );
	createInstance = (PFN_vkCreateInstance) VK_GetInstanceProcAddr( VK_NULL_HANDLE, "vkCreateInstance" );
	if ( !enumerateExtensions || !createInstance ) {
		Com_Printf( "...the Vulkan library has no vkCreateInstance\n" );
		VKimp_UnloadLibrary();
		return qfalse;
	}

	Com_Memset( &desc, 0, sizeof( desc ) );
	desc.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	desc.ppEnabledExtensionNames = enabled;

	// the extension that changes which devices are listed, as the renderer enables it
	if ( enumerateExtensions( NULL, &count, NULL ) == VK_SUCCESS && count > 0 ) {
		extensions = (VkExtensionProperties *) Z_Malloc( count * sizeof( *extensions ) );
		if ( enumerateExtensions( NULL, &count, extensions ) >= 0 ) {
			for ( i = 0; i < count; i++ ) {
				const VkInstanceCreateFlags flag = VK_InstanceFlagFor( extensions[i].extensionName );
				if ( flag ) {
					desc.flags |= flag;
					enabled[0] = extensions[i].extensionName;
					desc.enabledExtensionCount = 1;
					break;
				}
			}
		}
	}

	res = createInstance( &desc, NULL, &instance );
	if ( extensions )
		Z_Free( extensions );
	if ( res != VK_SUCCESS ) {
		Com_Printf( "...Vulkan can't make an instance (VkResult %i)\n", (int)res );
		VKimp_UnloadLibrary();
		return qfalse;
	}

	enumerateDevices = (PFN_vkEnumeratePhysicalDevices) VK_GetInstanceProcAddr( instance, "vkEnumeratePhysicalDevices" );
	destroyInstance = (PFN_vkDestroyInstance) VK_GetInstanceProcAddr( instance, "vkDestroyInstance" );
	res = enumerateDevices ? enumerateDevices( instance, &devices, NULL ) : VK_ERROR_INITIALIZATION_FAILED;
	if ( destroyInstance )
		destroyInstance( instance, NULL );
	VKimp_UnloadLibrary();

	if ( res < 0 || devices == 0 ) {
		Com_Printf( "...Vulkan lists no device\n" );
		return qfalse;
	}

	return qtrue;
}

#endif // USE_VULKAN_API
