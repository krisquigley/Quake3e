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
// vk_portability.h -- the instance flag that goes with an instance extension,
// for the Vulkan renderer's instance and CL_VulkanCanStart's check alike (#317)

#ifndef VK_PORTABILITY_H
#define VK_PORTABILITY_H

// With VK_KHR_portability_enumeration enabled and its flag set, an instance
// made through the Vulkan loader lists a portability implementation's devices
// too, such as MoltenVK's on macOS (#294); without them it lists none there.
// Needs q_shared.h and vulkan.h first.
static ID_INLINE VkInstanceCreateFlags VK_InstanceFlagFor( const char *extension )
{
	if ( Q_stricmp( extension, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME ) == 0 )
		return VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
	return 0;
}

#endif // VK_PORTABILITY_H
