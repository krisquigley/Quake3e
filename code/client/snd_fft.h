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
 * snd_fft.h -- real FFTs of power-of-two sizes, four signals at a time, for
 * fast convolution (the Ambisonics decode, snd_ambisonics.c, #194)
 *
 * Each call transforms FFT_LANES signals of the same size together, one per
 * SIMD lane, so every pass is whole vectors whatever its stride. A spectrum
 * of n real samples is n / 2 bins in split form: re and im are each
 * [n / 2][FFT_LANES], bin k of lane l at k * FFT_LANES + l. Bin 0 holds the
 * DC term in re and the Nyquist term (bin n / 2, also real) in im.
 *
 * The scale of the spectra is the module's own: FFT_Inverse of FFT_Forward's
 * spectra times FFT_FilterSpectra's is the circular convolution of the
 * signal with the filter, with no other factor. A plan is read-only once
 * made, so any thread may use it with work memory of its own.
 */

#ifndef SND_FFT_H
#define SND_FFT_H

#define FFT_LANES		4
#define FFT_MIN_SIZE	8
#define FFT_MAX_SIZE	4096

typedef struct fftPlan_s fftPlan_t;

// a plan for transforms of n real samples, a power of two from
// FFT_MIN_SIZE to FFT_MAX_SIZE; NULL for another n or out of memory
fftPlan_t	*FFT_NewPlan( int n );
void		FFT_FreePlan( fftPlan_t **plan );
int			FFT_Size( const fftPlan_t *plan );
// floats of work memory FFT_Forward and FFT_Inverse take
int			FFT_WorkFloats( const fftPlan_t *plan );

// the spectra of four signals of n samples each; a NULL lane is silence
void		FFT_Forward( const fftPlan_t *plan, const float *const in[FFT_LANES], float *re, float *im, float *work );
// four signals from their spectra: samples first to n - 1 of lane l into
// out[l][0] onwards (first a multiple of 4)
void		FFT_Inverse( const fftPlan_t *plan, const float *re, const float *im, float *const out[FFT_LANES], int first, float *work );
// y += x h, bin by bin
void		FFT_MulAdd( const fftPlan_t *plan, const float *xr, const float *xi, const float *hr, const float *hi, float *yr, float *yi );
// the spectra of four filters of taps samples (at most n; a NULL lane has
// none), computed in double precision and scaled for FFT_Inverse (above);
// 0 when out of memory
int			FFT_FilterSpectra( const fftPlan_t *plan, const float *const h[FFT_LANES], int taps, float *re, float *im );

#endif
