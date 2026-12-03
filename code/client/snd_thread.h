/*
===========================================================================
Threads, mutexes and atomic flags for the sound backends
(snd_spatial.c, snd_steamaudio.c and the tracer's workers, snd_tracer.c):
Win32 or pthreads.

A flag or counter that one thread writes and another reads is an
sndAtomic_t, read and written only through Snd_AtomicGet / Snd_AtomicSet /
Snd_AtomicExchange / Snd_AtomicAdd. A plain or volatile int gives no
ordering between threads in C, so sharing one is a data race. A set releases what the thread wrote before it, and a get
that sees the value acquires it (the MSVC Interlocked functions are full
barriers).
===========================================================================
*/

#ifndef SND_THREAD_H
#define SND_THREAD_H

#include "../qcommon/q_shared.h"

typedef void (*sndThreadFunc_t)( void );

// a thread's function with an argument (Snd_TaskStart); the task must last
// until the thread is joined
typedef struct {
	void	(*func)( void *arg );
	void	*arg;
} sndTask_t;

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
// adds x; returns the value before
static ID_INLINE int Snd_AtomicAdd( sndAtomic_t *v, int x ) { return InterlockedExchangeAdd( v, x ); }
static ID_INLINE int Snd_NumCPUs( void ) {
	SYSTEM_INFO info;
	GetSystemInfo( &info );
	return info.dwNumberOfProcessors > 0 ? (int)info.dwNumberOfProcessors : 1;
}

static DWORD WINAPI Snd_ThreadMain( LPVOID arg ) {
	( (sndThreadFunc_t)arg )();
	return 0;
}
static ID_INLINE qboolean Snd_ThreadStart( sndThread_t *t, sndThreadFunc_t func ) {
	*t = CreateThread( NULL, 0, Snd_ThreadMain, (LPVOID)func, 0, NULL );
	return *t != NULL;
}
static DWORD WINAPI Snd_TaskMain( LPVOID arg ) {
	const sndTask_t *task = (const sndTask_t *)arg;
	task->func( task->arg );
	return 0;
}
static ID_INLINE qboolean Snd_TaskStart( sndThread_t *t, sndTask_t *task ) {
	*t = CreateThread( NULL, 0, Snd_TaskMain, (LPVOID)task, 0, NULL );
	return *t != NULL;
}
static ID_INLINE void Snd_ThreadJoin( sndThread_t *t ) {
	WaitForSingleObject( *t, INFINITE );
	CloseHandle( *t );
}

#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>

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
// adds x; returns the value before
static ID_INLINE int Snd_AtomicAdd( sndAtomic_t *v, int x ) { return __atomic_fetch_add( v, x, __ATOMIC_ACQ_REL ); }
static ID_INLINE int Snd_NumCPUs( void ) {
	const long n = sysconf( _SC_NPROCESSORS_ONLN );
	return n > 0 ? (int)n : 1;
}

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
static void *Snd_TaskMain( void *arg ) {
	const sndTask_t *task = (const sndTask_t *)arg;
	task->func( task->arg );
	return NULL;
}
static ID_INLINE qboolean Snd_TaskStart( sndThread_t *t, sndTask_t *task ) {
	return pthread_create( t, NULL, Snd_TaskMain, task ) == 0 ? qtrue : qfalse;
}
static ID_INLINE void Snd_ThreadJoin( sndThread_t *t ) { pthread_join( *t, NULL ); }

#endif

#endif // SND_THREAD_H
