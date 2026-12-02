/****************************************************************************
 * myapps/music_doa/music_core.h
 *
 * Narrowband MUSIC direction-of-arrival estimation for a uniform linear
 * microphone array (ULA).  Pure C++ with no NuttX/STL dependency, so the
 * same code runs on Spresense and on a PC for verification.
 *
 * Angle convention (matches the results of CNN_MUSIC_0525.ipynb, whose
 * covariance conj(x) x^T flips the sign of its steering vector):
 *   theta > 0 : the source is on the higher-index microphone side,
 *               i.e. the sound reaches mic M-1 before mic 0.
 *   theta = 0 is broadside (front), range -90..+90 deg.
 *   a_m(theta) = exp(+j * 2*pi*f/c * m * d * sin(theta)),  m = 0..M-1
 ****************************************************************************/

#ifndef __MYAPPS_MUSIC_DOA_MUSIC_CORE_H
#define __MYAPPS_MUSIC_DOA_MUSIC_CORE_H

#include <stdint.h>

#define MUSIC_MAX_CH     8
#define MUSIC_MAX_FREQ   8
#define MUSIC_MAX_ANGLE  361

struct music_config
{
  int   fs;          /* Sampling rate [Hz]                                */
  int   nch;         /* Number of microphones used (2..MUSIC_MAX_CH)      */
  float spacing;     /* Microphone spacing [m]                            */
  float c;           /* Speed of sound [m/s]                              */
  float f0;          /* Center frequency [Hz]                             */
  float fd;          /* Half bandwidth [Hz] (uses f0-fd .. f0+fd)         */
  float fstep;       /* Frequency step [Hz]                               */
  int   seg;         /* Samples per estimate (e.g. 4800 = 0.1 s @48k)     */
  int   block;       /* Samples per snapshot block (e.g. 1200)            */
  int   hop;         /* Hop between snapshot blocks (e.g. 600)            */
  int   n_angle;     /* Angle grid points over -90..+90 (e.g. 181 = 1deg) */
  int   n_src;       /* Number of sources (signal subspace dimension)     */
  float min_level_db;/* Skip estimate if input level (dBFS) is below this */
};

struct music_result
{
  int   valid;       /* 1: angle is valid, 0: level too low              */
  float angle_deg;   /* Estimated angle [deg]                            */
  float level_db;    /* Input RMS level [dBFS]                           */
  float peak_ratio;  /* Spectrum peak / mean (sharpness, >1)             */
};

class music_doa
{
public:
  music_doa();
  ~music_doa();

  static void default_config(struct music_config *cfg);

  /* Allocate tables. Returns 0 on success, negative on error. */

  int init(const struct music_config *cfg);

  /* Estimate from one segment.
   *   pcm      : interleaved int16, at least cfg.seg frames
   *   stride   : number of interleaved channels in pcm (>= nch)
   *   ch_offset: first channel of the array within the frame
   */

  void estimate(const int16_t *pcm, int stride, int ch_offset,
                struct music_result *res);

  /* Spectrum of the last estimate (n_angle points, summed over freqs) */

  const float *spectrum() const { return _spec; }
  int n_angle() const { return _cfg.n_angle; }
  float angle_of(int k) const;

private:
  struct music_config _cfg;
  int    _nfreq;
  int    _nblk;
  float  _freqs[MUSIC_MAX_FREQ];
  float *_win;       /* block                                 */
  float *_cos;       /* nfreq * block  (window * cos)         */
  float *_sin;       /* nfreq * block  (window * sin)         */
  float *_ar;        /* nfreq * n_angle * nch  steering re    */
  float *_ai;        /* nfreq * n_angle * nch  steering im    */
  float *_spec;      /* n_angle                               */

  void release();
};

#endif /* __MYAPPS_MUSIC_DOA_MUSIC_CORE_H */
