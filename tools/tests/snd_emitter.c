/* Run from the repository root:
 * gcc -O2 -fno-strict-aliasing -ffunction-sections -fdata-sections tools/tests/snd_emitter.c \
 *   code/qcommon/q_shared.c code/qcommon/q_math.c -Wl,--gc-sections -o /tmp/snd-emitter && /tmp/snd-emitter
 *
 * s_emitter's test emitters (#387, snd_emitter.c) with the sound calls they
 * make recorded instead of played: an emitter added starts its sound at its
 * interval as its own entity, toggled off it goes silent (a loop is stopped),
 * toggled on it starts again, removed it is gone; a set saved and loaded comes
 * back the same; a sound restart registers the sounds again, and a new
 * gamestate clears them.
 */
#include "../../code/client/snd_emitter.c"

#include <stdarg.h>
#include <stdlib.h>

clientActive_t		cl;
clientConnection_t	clc;
clientStatic_t		cls;

void QDECL Com_Printf( const char *fmt, ... ) {
	va_list ap;
	if ( getenv( "VERBOSE" ) ) {
		va_start( ap, fmt );
		vprintf( fmt, ap );
		va_end( ap );
	}
}

void NORETURN QDECL Com_Error( errorParm_t level, const char *fmt, ... ) {
	va_list ap;
	va_start( ap, fmt );
	vprintf( fmt, ap );
	va_end( ap );
	exit( 2 );
}

// the command line, split at spaces
static char		argBuf[256];
static char		*args[16];
static int		argCount;

static void Command( const char *text ) {
	char *p;
	Q_strncpyz( argBuf, text, sizeof( argBuf ) );
	argCount = 0;
	for ( p = strtok( argBuf, " " ); p && argCount < 16; p = strtok( NULL, " " ) )
		args[argCount++] = p;
	S_Emitter_f();
}

int Cmd_Argc( void ) {
	return argCount;
}

const char *Cmd_Argv( int arg ) {
	return arg < argCount ? args[arg] : "";
}

// the sound calls, recorded
#define MAX_STARTS 4096
static struct { int time, entity, channel; sfxHandle_t sfx; vec3_t origin; } starts[MAX_STARTS];
static int		numStarts, numLoops, registrations;
static int		loopEntity, stoppedEntity;
static sfxHandle_t loopSfx;

void S_StartSound( vec3_t origin, int entnum, int entchannel, sfxHandle_t sfx ) {
	if ( numStarts < MAX_STARTS ) {
		starts[numStarts].time = cls.realtime;
		starts[numStarts].entity = entnum;
		starts[numStarts].channel = entchannel;
		starts[numStarts].sfx = sfx;
		VectorCopy( origin, starts[numStarts].origin );
	}
	numStarts++;
}

void S_AddLoopingSound( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfx ) {
	numLoops++;
	loopEntity = entityNum;
	loopSfx = sfx;
}

void S_StopLoopingSound( int entityNum ) {
	stoppedEntity = entityNum;
}

// any name but one with "missing" in it loads; the handle is its first letter
// after the last slash, plus a digit's value for the machine gun's variants
sfxHandle_t S_RegisterSound( const char *sample, qboolean compressed ) {
	const char *base = strrchr( sample, '/' ) ? strrchr( sample, '/' ) + 1 : sample;
	registrations++;
	if ( strstr( sample, "missing" ) )
		return 0;
	if ( !strncmp( base, "machgf", 6 ) )
		return 100 + base[6] - '0';
	return base[0];
}

// the view's ray hits a wall at x = 500 facing back along -x
void CM_BoxTrace( trace_t *results, const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs,
		clipHandle_t model, int brushmask, qboolean capsule ) {
	Com_Memset( results, 0, sizeof( *results ) );
	if ( end[0] <= 500 ) {
		results->fraction = 1.0f;
		VectorCopy( end, results->endpos );
		return;
	}
	results->fraction = ( 500 - start[0] ) / ( end[0] - start[0] );
	VectorSet( results->endpos, 500, start[1], start[2] );
	VectorSet( results->plane.normal, -1, 0, 0 );
}

// one file kept in memory
static char		fileName[MAX_QPATH];
static char		fileData[4096];
static int		fileLen = -1;

void FS_WriteFile( const char *qpath, const void *buffer, int size ) {
	Q_strncpyz( fileName, qpath, sizeof( fileName ) );
	memcpy( fileData, buffer, size );
	fileData[size] = 0;
	fileLen = size;
}

int FS_ReadFile( const char *qpath, void **buffer ) {
	if ( fileLen < 0 || strcmp( qpath, fileName ) ) {
		*buffer = NULL;
		return -1;
	}
	*buffer = fileData;
	return fileLen;
}

void FS_FreeFile( void *buffer ) {
}

static int failed;

static void Check( int ok, const char *what ) {
	if ( !ok ) {
		printf( "FAIL: %s\n", what );
		failed = 1;
	}
}

// the listener, where the cgame's view is once it runs
static vec3_t	head = { 100, 200, 300 };
static vec3_t	axis[3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
static int		cgameRunning;

static int		lateLoops;

// a client frame: the cgame's (S_Respatialize at its end), then S_Update.
// The spatial backend takes the loops in S_Respatialize, after the cgame has
// cleared them at its frame's start: one added in S_Update is never played.
static void Frame( void ) {
	int loops;
	if ( cgameRunning )
		S_Emitter_Respatialize( head, axis );
	loops = numLoops;
	S_Emitter_Frame();
	lateLoops += numLoops - loops;
}

// frames every 10 ms up to ms later; the starts made in them
static int Run( int ms ) {
	const int before = numStarts, end = cls.realtime + ms;
	while ( cls.realtime < end ) {
		cls.realtime += 10;
		Frame();
	}
	return numStarts - before;
}

static int StartsOf( int entity, int from ) {
	int i, count = 0;
	for ( i = from; i < numStarts && i < MAX_STARTS; i++ ) {
		if ( starts[i].entity == entity )
			count++;
	}
	return count;
}

int main( void ) {
	int i, mark, loops;

	cls.state = CA_ACTIVE;
	cls.realtime = 1000;
	Q_strncpyz( cl.mapname, "maps/q3dm6.bsp", sizeof( cl.mapname ) );

	// no listener yet: nothing is added
	Command( "s_emitter add" );
	Run( 200 );
	Check( numStarts == 0, "an emitter was added before the cgame placed the listener" );

	cgameRunning = 1;
	Frame();

	// 1: the machine gun where the listener stands, every 100 ms, its four sounds in turn
	Command( "s_emitter add" );
	Frame();
	Check( numStarts == 1, "the new emitter didn't fire at once" );
	Check( starts[0].entity == ENTITYNUM_MAX_NORMAL - 1 && starts[0].channel == CHAN_WEAPON,
		"emitter 1 isn't entity 1021 on CHAN_WEAPON" );
	Check( VectorCompare( starts[0].origin, head ), "emitter 1 isn't where the listener stands" );
	Run( 1000 );
	Check( numStarts == 11, "the machine gun didn't fire every 100 ms" );
	for ( i = 0; i < 4; i++ )
		Check( starts[i].sfx == 101 + i, "the machine gun's four sounds didn't play in turn" );

	// 2: a looped sound where the view hits the wall, pulled back off it
	Command( "s_emitter add aim sound/world/hum.wav 0" );
	mark = numStarts;
	loops = numLoops;
	Run( 100 );
	Check( numLoops - loops == 10 && loopEntity == ENTITYNUM_MAX_NORMAL - 2 && loopSfx == 'h',
		"emitter 2's loop wasn't added every frame as entity 1020" );
	Check( se_emitters[1].origin[0] == 496 && se_emitters[1].origin[1] == 200, "emitter 2 isn't by the wall the view hits" );
	Check( StartsOf( ENTITYNUM_MAX_NORMAL - 1, mark ) == 1, "emitter 1 stopped firing when 2 was added" );

	// 1 off: silent; 2 still loops
	Command( "s_emitter toggle 1" );
	mark = numStarts;
	loops = numLoops;
	Run( 500 );
	Check( numStarts == mark, "emitter 1 fired while off" );
	Check( numLoops - loops == 50, "emitter 2's loop stopped when 1 was switched off" );

	// 2 off: its loop is stopped and no longer added
	Command( "s_emitter toggle 2" );
	Check( stoppedEntity == ENTITYNUM_MAX_NORMAL - 2, "emitter 2's loop wasn't stopped" );
	loops = numLoops;
	Run( 500 );
	Check( numLoops == loops && numStarts == mark, "something played with every emitter off" );

	// all on, from all off; then all off, since some are on
	Command( "s_emitter toggle all" );
	Frame();
	Check( numStarts == mark + 1 && numLoops == loops + 1, "toggle all didn't switch both on at once" );
	Command( "s_emitter toggle all" );
	mark = numStarts;
	loops = numLoops;
	Run( 300 );
	Check( numStarts == mark && numLoops == loops, "toggle all with some on didn't switch all off" );
	Command( "s_emitter on 1" );
	Command( "s_emitter on 2" );

	// two of the same sound at once each play, as their own entity
	Command( "s_emitter add" );
	mark = numStarts;
	Run( 100 );
	Check( StartsOf( ENTITYNUM_MAX_NORMAL - 3, mark ) == StartsOf( ENTITYNUM_MAX_NORMAL - 1, mark )
		&& StartsOf( ENTITYNUM_MAX_NORMAL - 3, mark ) > 0, "emitters 1 and 3 don't each fire as their own entity" );

	// a sound that won't load adds nothing
	Command( "s_emitter add sound/missing.wav 250" );
	Check( !se_emitters[3].used, "an emitter was added with a sound that didn't load" );

	// removed: gone, and its number is the next one added
	Command( "s_emitter remove 1" );
	mark = numStarts;
	Run( 300 );
	Check( StartsOf( ENTITYNUM_MAX_NORMAL - 1, mark ) == 0, "emitter 1 fired after it was removed" );
	Command( "s_emitter add sound/weapons/shotgun/sshotf1b.wav 1000" );
	Check( se_emitters[0].used && se_emitters[0].interval == 1000, "the next emitter added didn't take number 1" );

	// saved, cleared, loaded: the same set
	Command( "s_emitter save listen" );
	Check( !strcmp( fileName, "spatial/q3dm6.listen.emitters" ), "the set wasn't saved beside the level's bake" );
	Command( "s_emitter clear" );
	mark = numStarts;
	loops = numLoops;
	Run( 300 );
	Check( numStarts == mark && numLoops == loops, "something played after s_emitter clear" );
	Command( "s_emitter load listen" );
	Check( se_emitters[0].used && se_emitters[1].used && se_emitters[2].used && !se_emitters[3].used,
		"the loaded set doesn't have the three emitters saved" );
	Check( se_emitters[1].interval == 0 && se_emitters[1].origin[0] == 496 && se_emitters[2].interval == 100,
		"the loaded emitters differ from those saved" );

	// a sound restart: the handles are registered again on the next frame
	i = registrations;
	S_Emitter_SoundShutdown();
	Frame();
	Check( registrations - i == 1 + 1 + 4, "the emitters' sounds weren't registered again after a sound restart" );

	// not in a level: nothing plays
	cls.state = CA_LOADING;
	mark = numStarts;
	loops = numLoops;
	Run( 300 );
	Check( numStarts == mark && numLoops == loops, "emitters played while no level was active" );
	cls.state = CA_ACTIVE;

	// a new gamestate (CL_ClearState): all gone, the loop stopped
	stoppedEntity = 0;
	S_Emitter_Clear();
	cgameRunning = 0;
	Check( stoppedEntity == ENTITYNUM_MAX_NORMAL - 2, "the loop wasn't stopped when the level changed" );
	mark = numStarts;
	Run( 300 );
	Check( numStarts == mark, "emitters played after the level changed" );
	Command( "s_emitter add" );
	Check( !se_emitters[0].used, "an emitter was added before the new level's listener was placed" );

	Check( lateLoops == 0, "a loop was added in S_Update, after the spatial backend took the frame's loops" );

	if ( !failed )
		puts( "PASS: emitters start, go silent, loop, save and load, and clear as expected" );
	return failed;
}
