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

/*
 * snd_sp_surfaces.h -- a cooked level's own sound class for its surfaces (#257)
 *
 * A level cooked by tools/assets/cook_level.py may carry, in
 * maps/<level>.props.json beside its BSP, a material for each pattern of
 * shader names: its "surfaces", in order. Each material has a "sound", one
 * of spMaterial_t's classes by name (spg_acoustics). The physics takes the
 * same entries (PB_SET_MAP_MATERIALS, code/physics/phys_batch.h), so a
 * surface is made of one material for both: the first entry whose pattern
 * matches its shader's name (Com_ShaderPatternMatch). A surface that matches
 * none, and every surface of a level without the file (the retail maps),
 * keeps the guess from its flags and name (SPG_Material).
 *
 * Include after snd_local.h (spMaterial_t), which has no include guard.
 */
#ifndef SND_SP_SURFACES_H
#define SND_SP_SURFACES_H

#define SP_PROPS_FORMAT		1		// the props file's "format" this engine reads (cook_level.py's FORMAT)

typedef struct {
	char	pattern[MAX_QPATH];		// a shader pattern
	int		material;				// spMaterial_t; -1 when its material's sound is no class known here
} spSurfaceEntry_t;

typedef struct {
	char				file[MAX_OSPATH];	// the props file looked for
	qboolean			found;				// it was read, with or without surfaces
	int					num;
	spSurfaceEntry_t	*entry;
} spSurfaceTable_t;

// the level's entries, from the props file beside bspName (maps/<level>.bsp);
// none when there is no file, it has no surfaces, or it can't be read (which
// prints why). Main thread: it reads a file
void			SP_LoadSurfaceTable( spSurfaceTable_t *table, const char *bspName );
void			SP_FreeSurfaceTable( spSurfaceTable_t *table );

// the material of a surface with this shader and these flags: the first
// entry of table (NULL for none) that matches, else the guess from its flags
// and name; entry (NULL for none) gets that entry, -1 for the guess
spMaterial_t	SP_SurfaceMaterial( const spSurfaceTable_t *table, const char *shader, int surfaceFlags, int *entry );

// s_surfaceMaterials: what each shader of the map bspName gives its surfaces in
// the sound geometry, and where from. Main thread
void			SP_PrintSurfaceMaterials( const char *bspName );

// a shader of a map's sound geometry (SP_MapShaderMaterials, snd_geometry.c)
typedef struct {
	char	shader[MAX_QPATH];
	int		material;			// spMaterial_t
	int		entry;				// the table's entry it came from; -1: guessed from its flags and name
	int		numSurfaces;		// the map's draw surfaces with it
} spShaderMaterial_t;

// SP_LoadMapGeometry with the level's table read already (snd_geometry.c)
spGeometry_t	*SP_LoadMapGeometryWith( const char *bspName, const spSurfaceTable_t *table );

// the shaders of bspName's draw surfaces that its sound geometry reads (solid,
// not sky or nodraw), each with the material it gives them under table, into
// out (up to max); how many, or -1 if the map can't be read. Main thread
int				SP_MapShaderMaterials( const char *bspName, const spSurfaceTable_t *table, spShaderMaterial_t *out, int max );

#endif // SND_SP_SURFACES_H
