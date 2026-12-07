/* Run from the repository root:
 * gcc -O2 -fno-strict-aliasing -ffunction-sections -fdata-sections tools/tests/snd_loop_handle.c \
 *   code/qcommon/q_shared.c -Wl,--gc-sections -o /tmp/snd-loop-handle && /tmp/snd-loop-handle
 *
 * Sound handle 0 loops nothing, whichever mixer plays (#382): the shared
 * layer (snd_main.c) drops S_AddLoopingSound and S_AddRealLoopingSound with
 * it before the backend sees them. CPMA's cgame passes 0 for a data entity's
 * loopSound with no configstring, which both mixers played as
 * sound/feedback/hit.wav, their handle 0, five times a second all game.
 */
#include "../../code/client/snd_main.c"

static int loops, realLoops;
static sfxHandle_t lastLoop, lastRealLoop;

static void Loop( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfx ) {
	loops++;
	lastLoop = sfx;
}

static void RealLoop( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfx ) {
	realLoops++;
	lastRealLoop = sfx;
}

int main( void ) {
	const vec3_t origin = { 0, 0, 0 };
	int failed = 0;

	si.AddLoopingSound = Loop;
	si.AddRealLoopingSound = RealLoop;

	S_AddLoopingSound( 139, origin, origin, 0 );
	S_AddRealLoopingSound( 139, origin, origin, 0 );
	if ( loops || realLoops ) {
		printf( "FAIL: handle 0 reached the backend (%d loops, %d real loops)\n", loops, realLoops );
		failed = 1;
	}

	S_AddLoopingSound( 139, origin, origin, 3 );
	S_AddRealLoopingSound( 139, origin, origin, 4 );
	if ( loops != 1 || lastLoop != 3 || realLoops != 1 || lastRealLoop != 4 ) {
		printf( "FAIL: a registered handle didn't reach the backend (%d loops, %d real loops)\n", loops, realLoops );
		failed = 1;
	}

	if ( !failed )
		puts( "PASS: loops with handle 0 are dropped, others reach the backend" );
	return failed;
}
