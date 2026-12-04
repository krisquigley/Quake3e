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
 * snd_sp_surfaces.c -- a cooked level's own sound class for its surfaces (#257)
 * (see snd_sp_surfaces.h)
 */

#include "snd_local.h"
#include "snd_sp_surfaces.h"
#include "../physics/phys_batch.h"	// PB_MAX_MAP_MATERIALS: the most surfaces the physics takes

// the engine's one copy of json.h's functions (renderer2, which has its own, isn't built)
#define JSON_IMPLEMENTATION
#include "../qcommon/json.h"
#undef JSON_IMPLEMENTATION


// a sound class by the name a level's materials give it; -1 for none
static int SPS_MaterialByName( const char *name ) {
	int i;
	for ( i = 0; i < SP_NUM_MATERIALS; i++ ) {
		if ( !Q_stricmp( name, spg_acoustics[i].name ) )
			return i;
	}
	return -1;
}


/*
Reads a props file's surfaces into table. Returns why they can't be used,
or NULL when they can (or the file has none). More surfaces than the
physics takes (PB_MAX_MAP_MATERIALS) are refused, as the physics refuses
them. An entry whose sound is no class known here keeps its place, so that
its surfaces stay its own as they are for the physics, and they keep the
guess from their flags and name.
*/
static const char *SPS_Parse( spSurfaceTable_t *table, const char *json, const char *end ) {
	const char *v, *surfaces, *e;
	int n, i;

	while ( json < end && ( *json == ' ' || *json == '\t' || *json == '\r' || *json == '\n' ) )
		json++;
	if ( JSON_ValueGetType( json, end ) != JSONTYPE_OBJECT )
		return "not a JSON object";
	v = JSON_ObjectGetNamedValue( json, end, "format" );
	if ( JSON_ValueGetType( v, end ) != JSONTYPE_VALUE || JSON_ValueGetInt( v, end ) != SP_PROPS_FORMAT )
		return va( "not format %i", SP_PROPS_FORMAT );
	surfaces = JSON_ObjectGetNamedValue( json, end, "surfaces" );
	if ( !surfaces )
		return NULL;
	if ( JSON_ValueGetType( surfaces, end ) != JSONTYPE_ARRAY )
		return "its surfaces are not a list";

	n = JSON_ArrayGetIndex( surfaces, end, NULL, 0 );
	if ( n > PB_MAX_MAP_MATERIALS )
		return va( "%i surfaces, more than the %i the physics takes", n, PB_MAX_MAP_MATERIALS );
	table->entry = calloc( MAX( n, 1 ), sizeof( *table->entry ) );
	if ( !table->entry )
		return "no memory for its surfaces";
	for ( e = JSON_ArrayGetFirstValue( surfaces, end ), i = 0; e && i < n; e = JSON_ArrayGetNextValue( e, end ), i++ ) {
		spSurfaceEntry_t *s = &table->entry[i];
		const char *shader, *material, *sound;
		char name[32];
		unsigned int len = 0;

		if ( JSON_ValueGetType( e, end ) != JSONTYPE_OBJECT )
			return va( "surfaces[%i] is not an object", i );
		shader = JSON_ObjectGetNamedValue( e, end, "shader" );
		material = JSON_ObjectGetNamedValue( e, end, "material" );
		if ( JSON_ValueGetType( shader, end ) == JSONTYPE_STRING )
			len = JSON_ValueGetString( shader, end, s->pattern, sizeof( s->pattern ) );
		if ( len < 1 || len >= sizeof( s->pattern ) )
			return va( "surfaces[%i] has no shader pattern of 1 to %i characters", i, (int)sizeof( s->pattern ) - 1 );
		if ( JSON_ValueGetType( material, end ) != JSONTYPE_OBJECT )
			return va( "surfaces[%i] has no material", i );
		sound = JSON_ObjectGetNamedValue( material, end, "sound" );
		s->material = -1;
		if ( JSON_ValueGetType( sound, end ) == JSONTYPE_STRING && JSON_ValueGetString( sound, end, name, sizeof( name ) ) < sizeof( name ) )
			s->material = SPS_MaterialByName( name );
		if ( s->material < 0 ) {
			Com_Printf( S_COLOR_YELLOW "sound geometry: %s: surfaces[%i] (%s) has no sound class known here; "
				"its surfaces keep the guess from their flags and names\n", table->file, i, s->pattern );
		}
	}
	table->num = i;
	return NULL;
}


void SP_LoadSurfaceTable( spSurfaceTable_t *table, const char *bspName ) {
	union { void *v; char *c; } buf;
	char base[MAX_OSPATH];
	const char *why;
	int length;

	Com_Memset( table, 0, sizeof( *table ) );
	COM_StripExtension( bspName, base, sizeof( base ) );
	Com_sprintf( table->file, sizeof( table->file ), "%s.props.json", base );
	length = FS_ReadFile( table->file, &buf.v );
	if ( !buf.v )
		return;
	table->found = qtrue;
	why = SPS_Parse( table, buf.c, buf.c + length );
	FS_FreeFile( buf.v );
	if ( why ) {
		Com_Printf( S_COLOR_YELLOW "sound geometry: %s: %s; every surface keeps the guess from its flags and name\n",
			table->file, why );
		free( table->entry );
		table->entry = NULL;
		table->num = 0;
	}
}


void SP_FreeSurfaceTable( spSurfaceTable_t *table ) {
	free( table->entry );
	table->entry = NULL;
	table->num = 0;
}


spMaterial_t SP_SurfaceMaterial( const spSurfaceTable_t *table, const char *shader, int surfaceFlags, int *entry ) {
	int i;
	for ( i = 0; table && i < table->num; i++ ) {
		if ( Com_ShaderPatternMatch( table->entry[i].pattern, shader ) ) {
			if ( entry )
				*entry = i;
			return table->entry[i].material >= 0 ? (spMaterial_t)table->entry[i].material : SPG_Material( shader, surfaceFlags );
		}
	}
	if ( entry )
		*entry = -1;
	return SPG_Material( shader, surfaceFlags );
}


// the triangles of each material in geom, the world's and its inline models'
static int SPS_CountMaterials( const spGeometry_t *geom, int count[SP_NUM_MATERIALS] ) {
	int i, m, total = 0;
	for ( m = 0; m < ( geom->numModels ? geom->numModels : 1 ); m++ ) {
		const spGeometry_t *g = m ? geom->models[m] : geom;
		for ( i = 0; g && i < g->numTris; i++ ) {
			if ( g->materials[i] >= 0 && g->materials[i] < SP_NUM_MATERIALS )
				count[g->materials[i]]++;
			total++;
		}
	}
	return total;
}


void SP_PrintSurfaceMaterials( const char *bspName ) {
	spSurfaceTable_t table;
	spShaderMaterial_t *list;
	spGeometry_t *geom;
	int n, i;

	SP_LoadSurfaceTable( &table, bspName );
	list = malloc( MAX_MAP_SHADERS * sizeof( *list ) );
	n = SP_MapShaderMaterials( bspName, &table, list, MAX_MAP_SHADERS );
	if ( n < 0 ) {
		Com_Printf( "s_surfaceMaterials: can't read %s\n", bspName );
	} else {
		if ( table.found )
			Com_Printf( "s_surfaceMaterials: %s: %i surface entries in %s\n", bspName, table.num, table.file );
		else
			Com_Printf( "s_surfaceMaterials: %s: no %s; every surface by its flags and name\n", bspName, table.file );
		for ( i = 0; i < n; i++ ) {
			const spShaderMaterial_t *s = &list[i];
			const char *from;
			if ( s->entry < 0 )
				from = "by its flags and name";
			else if ( table.entry[s->entry].material < 0 )
				from = va( "from surfaces[%i] (%s), whose sound is unknown: by its flags and name", s->entry, table.entry[s->entry].pattern );
			else
				from = va( "from surfaces[%i] (%s)", s->entry, table.entry[s->entry].pattern );
			Com_Printf( "  %s: %s, %s, %i surface%s\n", s->shader, spg_acoustics[s->material].name, from,
				s->numSurfaces, s->numSurfaces == 1 ? "" : "s" );
		}
		// and what the geometry the reflections use (SP_LoadMapGeometry) is made of, with the same table
		geom = SP_LoadMapGeometryWith( bspName, &table );
		if ( geom ) {
			int count[SP_NUM_MATERIALS], total;
			char made[256];
			Com_Memset( count, 0, sizeof( count ) );
			total = SPS_CountMaterials( geom, count );
			made[0] = '\0';
			for ( i = 0; i < SP_NUM_MATERIALS; i++ ) {
				if ( count[i] )
					Q_strcat( made, sizeof( made ), va( "%s%s %i", made[0] ? ", " : "", spg_acoustics[i].name, count[i] ) );
			}
			Com_Printf( "s_surfaceMaterials: %s: the sound geometry's %i triangles: %s\n", bspName, total, made );
			SP_FreeGeometry( geom );
		}
	}
	free( list );
	SP_FreeSurfaceTable( &table );
}
