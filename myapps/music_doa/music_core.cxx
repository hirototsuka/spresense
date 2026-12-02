/****************************************************************************
 * myapps/music_doa/music_core.cxx
 *
 * Narrowband MUSIC DOA for a uniform linear array.
 *
 *  1. Split one segment into overlapping snapshot blocks.
 *  2. For each analysis frequency, compute the windowed DFT of every
 *     channel per block and average the spatial covariance R = E[x x^H].
 *  3. Eigen-decompose R (Hermitian NxN embedded as a real symmetric 2Nx2N
 *     matrix [[Re,-Im],[Im,Re]], solved with the cyclic Jacobi method).
 *  4. MUSIC pseudo spectrum P(theta) = 1 / sum_noise |a(theta)^H e|^2,
 *     normalized per frequency and summed over frequencies.
 ****************************************************************************/

#include "music_core.h"

#include <stdlib.h>
#include <string.h>

/* On Spresense (NuttX + toolchain libm) the C++ <math.h>/<cmath> wrappers
 * hide the C declarations, so use the GCC builtins (same libm functions).
 */

#define sinf(x)   __builtin_sinf(x)
#define cosf(x)   __builtin_cosf(x)
#define sqrtf(x)  __builtin_sqrtf(x)
#define fabsf(x)  __builtin_fabsf(x)
#define log10f(x) __builtin_log10f(x)
#define sqrt(x)   __builtin_sqrt(x)

#define PI_F 3.14159265358979f

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/* Cyclic Jacobi eigen decomposition of a real symmetric n x n matrix.
 * a (row-major) is destroyed; eigenvalues -> w, eigenvectors -> columns of v.
 */

static void jacobi_eig(float *a, int n, float *w, float *v)
{
  for (int i = 0; i < n; i++)
    {
      for (int j = 0; j < n; j++)
        {
          v[i * n + j] = (i == j) ? 1.0f : 0.0f;
        }
    }

  for (int sweep = 0; sweep < 50; sweep++)
    {
      float off = 0.0f;
      float diag = 0.0f;
      for (int p = 0; p < n; p++)
        {
          diag += a[p * n + p] * a[p * n + p];
          for (int q = p + 1; q < n; q++)
            {
              off += a[p * n + q] * a[p * n + q];
            }
        }

      if (off <= 1e-12f * (diag + 1e-30f))
        {
          break;
        }

      for (int p = 0; p < n - 1; p++)
        {
          for (int q = p + 1; q < n; q++)
            {
              float apq = a[p * n + q];
              if (fabsf(apq) < 1e-30f)
                {
                  continue;
                }

              float theta = (a[q * n + q] - a[p * n + p]) / (2.0f * apq);
              float t = 1.0f / (fabsf(theta) + sqrtf(theta * theta + 1.0f));
              if (theta < 0.0f)
                {
                  t = -t;
                }

              float c = 1.0f / sqrtf(t * t + 1.0f);
              float s = t * c;

              for (int k = 0; k < n; k++)     /* columns p, q */
                {
                  float akp = a[k * n + p];
                  float akq = a[k * n + q];
                  a[k * n + p] = c * akp - s * akq;
                  a[k * n + q] = s * akp + c * akq;
                }

              for (int k = 0; k < n; k++)     /* rows p, q */
                {
                  float apk = a[p * n + k];
                  float aqk = a[q * n + k];
                  a[p * n + k] = c * apk - s * aqk;
                  a[q * n + k] = s * apk + c * aqk;
                }

              for (int k = 0; k < n; k++)     /* eigenvectors */
                {
                  float vkp = v[k * n + p];
                  float vkq = v[k * n + q];
                  v[k * n + p] = c * vkp - s * vkq;
                  v[k * n + q] = s * vkp + c * vkq;
                }
            }
        }
    }

  for (int i = 0; i < n; i++)
    {
      w[i] = a[i * n + i];
    }
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

music_doa::music_doa()
  : _nfreq(0), _nblk(0), _win(NULL), _cos(NULL), _sin(NULL),
    _ar(NULL), _ai(NULL), _spec(NULL)
{
  default_config(&_cfg);
}

music_doa::~music_doa()
{
  release();
}

void music_doa::release()
{
  free(_win);  _win = NULL;
  free(_cos);  _cos = NULL;
  free(_sin);  _sin = NULL;
  free(_ar);   _ar = NULL;
  free(_ai);   _ai = NULL;
  free(_spec); _spec = NULL;
}

void music_doa::default_config(struct music_config *cfg)
{
  cfg->fs           = 48000;
  cfg->nch          = 4;
  cfg->spacing      = 0.17f;
  cfg->c            = 340.0f;
  cfg->f0           = 400.0f;
  cfg->fd           = 10.0f;
  cfg->fstep        = 10.0f;
  cfg->seg          = 4800;     /* 0.1 s  (= T / f in the notebook) */
  cfg->block        = 1200;     /* 25 ms snapshot                   */
  cfg->hop          = 600;
  cfg->n_angle      = 181;      /* 1 deg step                       */
  cfg->n_src        = 1;
  cfg->min_level_db = -90.0f;
}

float music_doa::angle_of(int k) const
{
  return -90.0f + 180.0f * (float)k / (float)(_cfg.n_angle - 1);
}

int music_doa::init(const struct music_config *cfg)
{
  release();
  _cfg = *cfg;

  if (_cfg.nch < 2 || _cfg.nch > MUSIC_MAX_CH ||
      _cfg.n_src < 1 || _cfg.n_src >= _cfg.nch ||
      _cfg.n_angle < 2 || _cfg.n_angle > MUSIC_MAX_ANGLE ||
      _cfg.block <= 0 || _cfg.hop <= 0 || _cfg.seg < _cfg.block)
    {
      return -1;
    }

  _nfreq = 0;
  if (_cfg.fd <= 0.0f || _cfg.fstep <= 0.0f)
    {
      _freqs[_nfreq++] = _cfg.f0;
    }
  else
    {
      for (float f = _cfg.f0 - _cfg.fd;
           f <= _cfg.f0 + _cfg.fd + 1e-3f && _nfreq < MUSIC_MAX_FREQ;
           f += _cfg.fstep)
        {
          _freqs[_nfreq++] = f;
        }
    }

  _nblk = (_cfg.seg - _cfg.block) / _cfg.hop + 1;

  int nb = _cfg.block;
  int na = _cfg.n_angle;
  int nc = _cfg.nch;

  _win  = (float *)malloc(sizeof(float) * nb);
  _cos  = (float *)malloc(sizeof(float) * _nfreq * nb);
  _sin  = (float *)malloc(sizeof(float) * _nfreq * nb);
  _ar   = (float *)malloc(sizeof(float) * _nfreq * na * nc);
  _ai   = (float *)malloc(sizeof(float) * _nfreq * na * nc);
  _spec = (float *)malloc(sizeof(float) * na);
  if (!_win || !_cos || !_sin || !_ar || !_ai || !_spec)
    {
      release();
      return -2;
    }

  for (int n = 0; n < nb; n++)                         /* Hann window */
    {
      _win[n] = 0.5f - 0.5f * cosf(2.0f * PI_F * n / (float)(nb - 1));
    }

  for (int fi = 0; fi < _nfreq; fi++)
    {
      float w = 2.0f * PI_F * _freqs[fi] / (float)_cfg.fs;
      for (int n = 0; n < nb; n++)
        {
          _cos[fi * nb + n] = _win[n] * cosf(w * n);
          _sin[fi * nb + n] = _win[n] * sinf(w * n);
        }

      float k0 = 2.0f * PI_F * _freqs[fi] / _cfg.c * _cfg.spacing;
      for (int k = 0; k < na; k++)
        {
          float s = sinf(angle_of(k) * PI_F / 180.0f);
          for (int m = 0; m < nc; m++)
            {
              float ph = k0 * (float)m * s;
              _ar[(fi * na + k) * nc + m] = cosf(ph);
              _ai[(fi * na + k) * nc + m] = sinf(ph);
            }
        }
    }

  return 0;
}

void music_doa::estimate(const int16_t *pcm, int stride, int ch_offset,
                         struct music_result *res)
{
  const int nc = _cfg.nch;
  const int nb = _cfg.block;
  const int na = _cfg.n_angle;
  const int n2 = 2 * nc;

  /* Input level */

  double sq = 0.0;
  for (int n = 0; n < _cfg.seg; n++)
    {
      for (int m = 0; m < nc; m++)
        {
          float x = (float)pcm[n * stride + ch_offset + m];
          sq += (double)x * x;
        }
    }

  float rms = (float)sqrt(sq / ((double)_cfg.seg * nc));
  res->level_db = 20.0f * log10f(rms / 32768.0f + 1e-12f);
  res->valid = 0;
  res->angle_deg = 0.0f;
  res->peak_ratio = 0.0f;

  for (int k = 0; k < na; k++)
    {
      _spec[k] = 0.0f;
    }

  if (res->level_db < _cfg.min_level_db)
    {
      return;
    }

  float rr[MUSIC_MAX_CH * MUSIC_MAX_CH];
  float ri[MUSIC_MAX_CH * MUSIC_MAX_CH];
  float xr[MUSIC_MAX_CH];
  float xi[MUSIC_MAX_CH];
  float big[4 * MUSIC_MAX_CH * MUSIC_MAX_CH];
  float vec[4 * MUSIC_MAX_CH * MUSIC_MAX_CH];
  float eig[2 * MUSIC_MAX_CH];
  int   order[2 * MUSIC_MAX_CH];

  for (int fi = 0; fi < _nfreq; fi++)
    {
      const float *cw = &_cos[fi * nb];
      const float *sw = &_sin[fi * nb];

      memset(rr, 0, sizeof(rr));
      memset(ri, 0, sizeof(ri));

      /* Spatial covariance averaged over snapshot blocks */

      for (int b = 0; b < _nblk; b++)
        {
          const int16_t *p = &pcm[(b * _cfg.hop) * stride + ch_offset];
          for (int m = 0; m < nc; m++)
            {
              float sr = 0.0f;
              float si = 0.0f;
              for (int n = 0; n < nb; n++)
                {
                  float x = (float)p[n * stride + m];
                  sr += x * cw[n];
                  si -= x * sw[n];
                }

              xr[m] = sr;
              xi[m] = si;
            }

          for (int i = 0; i < nc; i++)       /* R += x x^H */
            {
              for (int j = 0; j < nc; j++)
                {
                  rr[i * nc + j] += xr[i] * xr[j] + xi[i] * xi[j];
                  ri[i * nc + j] += xi[i] * xr[j] - xr[i] * xi[j];
                }
            }
        }

      /* Normalize by trace (keeps float precision independent of level) */

      float tr = 0.0f;
      for (int i = 0; i < nc; i++)
        {
          tr += rr[i * nc + i];
        }

      if (tr <= 0.0f)
        {
          continue;
        }

      /* Real symmetric embedding [[Re, -Im], [Im, Re]] */

      for (int i = 0; i < nc; i++)
        {
          for (int j = 0; j < nc; j++)
            {
              float re = rr[i * nc + j] / tr;
              float im = ri[i * nc + j] / tr;
              big[i * n2 + j]               = re;
              big[i * n2 + (j + nc)]        = -im;
              big[(i + nc) * n2 + j]        = im;
              big[(i + nc) * n2 + (j + nc)] = re;
            }
        }

      jacobi_eig(big, n2, eig, vec);

      /* Sort eigenvalues ascending (insertion sort, n2 <= 16) */

      for (int i = 0; i < n2; i++)
        {
          order[i] = i;
        }

      for (int i = 1; i < n2; i++)
        {
          int key = order[i];
          int j = i - 1;
          while (j >= 0 && eig[order[j]] > eig[key])
            {
              order[j + 1] = order[j];
              j--;
            }

          order[j + 1] = key;
        }

      /* Each complex eigenvector appears twice in the embedding, so the
       * noise subspace uses the 2*(N - n_src) smallest real eigenvectors.
       */

      int n_noise = 2 * (nc - _cfg.n_src);
      float pmax = 0.0f;
      float pf[MUSIC_MAX_ANGLE];

      for (int k = 0; k < na; k++)
        {
          const float *ar = &_ar[(fi * na + k) * nc];
          const float *ai = &_ai[(fi * na + k) * nc];
          float proj = 0.0f;
          for (int e = 0; e < n_noise; e++)
            {
              int col = order[e];
              float pr = 0.0f;
              float pi = 0.0f;
              for (int m = 0; m < nc; m++)
                {
                  float ex = vec[m * n2 + col];
                  float ey = vec[(m + nc) * n2 + col];
                  pr += ar[m] * ex + ai[m] * ey;     /* conj(a) * (x+jy) */
                  pi += ar[m] * ey - ai[m] * ex;
                }

              proj += pr * pr + pi * pi;
            }

          pf[k] = 1.0f / (proj + 1e-12f);
          if (pf[k] > pmax)
            {
              pmax = pf[k];
            }
        }

      for (int k = 0; k < na; k++)
        {
          _spec[k] += pf[k] / pmax;
        }
    }

  int best = 0;
  float sum = 0.0f;
  for (int k = 0; k < na; k++)
    {
      sum += _spec[k];
      if (_spec[k] > _spec[best])
        {
          best = k;
        }
    }

  res->valid = (sum > 0.0f);
  res->angle_deg = angle_of(best);
  res->peak_ratio = (sum > 0.0f) ? _spec[best] / (sum / na) : 0.0f;
}
