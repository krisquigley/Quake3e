/*
===========================================================================
Threads, mutexes and atomic flags for the sound backends
(snd_spatial.c and snd_steamaudio.c): Win32 or pthreads.

A flag that one thread writes and another reads is an sndAtomic_t, read and
written only through Snd_AtomicGet / Snd_AtomicSet / Snd_AtomicExchange. A
plain or volatile int gives no ordering between threads in C, so sharing one
is a data race. A set releases what the thread wrote before it, and a get
that sees the value acquires it (the MSVC Interlocked functions are full
barriers).
===========================================================================
*/

#ifndef SND_THREAD_H
#define SND_THREAD_H

#include "../qcommon/q_shared.h"

typedef void (*sndThreadFunc_t)( void );

#ifdef _WIN32
#include <windows.h>

typedef HANDLE				sndThread_t;
typedef CRITICAL_SECTION	sndMutex_t;
typedef volatile LONG		sndAtomic_t;

static ID_INLINE void Snd_MutexInit( sndMutex_t *m ) { InitializeCriticalSection( m ); }
static ID_INLINE void Snd_MutexDestroy( sndMutex_t *m ) { DeleteCriticalSection( m ); }
static ID_INLINE void Snd_Lock( sndMutex_t *m ) { EnterCriticalSection( m ); }
static ID_INLINE void Snd_Unlock( sndMutex_t *m ) { LeaveCriticalSection( m ); }
static ID_INLINE qboolean Snd_TryLock( sndMutex_t *m ) { return TryEnterCriticalSection( m ) ? qtrue : qfalse; }
static ID_INLINE void Snd_SleepMs( int ms ) { Sleep( ms ); }
static ID_INLINE int Snd_AtomicGet( sndAtomic_t *v ) { return InterlockedCompareExchange( v, 0, 0 ); }
static ID_INLINE void Snd_AtomicSet( sndAtomic_t *v, int x ) { InterlockedExchange( v, x ); }
static ID_INLINE int Snd_AtomicExchange( sndAtomic_t *v, int x ) { return InterlockedExchange( v, x ); }

static DWORD WINAPI Snd_ThreadMain( LPVOID arg ) {
	( (sndThreadFunc_t)arg )();
	return 0;
}
static ID_INLINE qboolean Snd_ThreadStart( sndThread_t *t, sndThreadFunc_t func ) {
	*t = CreateThread( NULL, 0, Snd_ThreadMain, (LPVOID)func, 0, NULL );
	return *t != NULL;
}
static ID_INLINE void Snd_ThreadJoin( sndThread_t *t ) {
	WaitForSingleObject( *t, INFINITE );
	CloseHandle( *t );
}

#else
#include <pthread.h>
#include <time.h>

typedef pthread_t			sndThread_t;
typedef pthread_mutex_t		sndMutex_t;
typedef int					sndAtomic_t;

static ID_INLINE void Snd_MutexInit( sndMutex_t *m ) { pthread_mutex_init( m, NULL ); }
static ID_INLINE void Snd_MutexDestroy( sndMutex_t *m ) { pthread_mutex_destroy( m ); }
static ID_INLINE void Snd_Lock( sndMutex_t *m ) { pthread_mutex_lock( m ); }
static ID_INLINE void Snd_Unlock( sndMutex_t *m ) { pthread_mutex_unlock( m ); }
static ID_INLINE qboolean Snd_TryLock( sndMutex_t *m ) { return pthread_mutex_trylock( m ) == 0 ? qtrue : qfalse; }
static ID_INLINE void Snd_SleepMs( int ms ) {
	struct timespec ts;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = ( ms % 1000 ) * 1000000L;
	nanosleep( &ts, NULL );
}
static ID_INLINE int Snd_AtomicGet( sndAtomic_t *v ) { return __atomic_load_n( v, __ATOMIC_ACQUIRE ); }
static ID_INLINE void Snd_AtomicSet( sndAtomic_t *v, int x ) { __atomic_store_n( v, x, __ATOMIC_RELEASE ); }
static ID_INLINE int Snd_AtomicExchange( sndAtomic_t *v, int x ) { return __atomic_exchange_n( v, x, __ATOMIC_ACQ_REL ); }

static void *Snd_ThreadMain( void *arg ) {
	sndThreadFunc_t func;
	memcpy( &func, &arg, sizeof( func ) );	// object to function pointer, as POSIX allows
	func();
	return NULL;
}
static ID_INLINE qboolean Snd_ThreadStart( sndThread_t *t, sndThreadFunc_t func ) {
	void *arg;
	memcpy( &arg, &func, sizeof( arg ) );
	return pthread_create( t, NULL, Snd_ThreadMain, arg ) == 0 ? qtrue : qfalse;
}
static ID_INLINE void Snd_ThreadJoin( sndThread_t *t ) { pthread_join( *t, NULL ); }

#endif

#endif // SND_THREAD_H
