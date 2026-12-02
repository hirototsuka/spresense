/* PC test for music_core (not built for Spresense).
 *
 *   g++ -O2 -I.. test_music_core.cxx ../music_core.cxx -o test_music_core
 *   ./test_music_core               # synthetic plane waves
 *   ./test_music_core file.wav ch0 nch spacing [f0 fd c]   # 16-bit PCM WAV
 */

#include "music_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static float frand()
{
  return (float)rand() / (float)RAND_MAX * 2.0f - 1.0f;
}

static int synthetic(int nch, float spacing, float snr_db)
{
  struct music_config cfg;
  music_doa::default_config(&cfg);
  cfg.nch = nch;
  cfg.spacing = spacing;

  music_doa doa;
  if (doa.init(&cfg) != 0)
    {
      printf("init failed\n");
      return 1;
    }

  const int n = cfg.seg;
  int16_t *pcm = (int16_t *)malloc(sizeof(int16_t) * n * nch);
  float amp = 3000.0f;
  float noise = amp / powf(10.0f, snr_db / 20.0f);
  float maxerr = 0.0f;

  printf("nch=%d spacing=%.3f m SNR=%.0f dB\n", nch, spacing, snr_db);
  printf("  true[deg]  est[deg]  err  level[dBFS]  peak\n");
  for (float th = -60.0f; th <= 60.0f; th += 15.0f)
    {
      float s = sinf(th * 3.14159265f / 180.0f);
      for (int i = 0; i < n; i++)
        {
          float t = (float)i / cfg.fs;
          for (int m = 0; m < nch; m++)
            {
              /* theta > 0: sound reaches the higher-index mic first */

              float tau = -m * spacing * s / cfg.c;
              float x = amp * sinf(2.0f * 3.14159265f * cfg.f0 * (t - tau))
                        + noise * frand();
              pcm[i * nch + m] = (int16_t)x;
            }
        }

      struct music_result r;
      doa.estimate(pcm, nch, 0, &r);
      float err = fabsf(r.angle_deg - th);
      if (err > maxerr)
        {
          maxerr = err;
        }

      printf("  %8.1f  %8.1f  %4.1f  %10.1f  %5.1f\n",
             th, r.angle_deg, err, r.level_db, r.peak_ratio);
    }

  printf("  max error = %.1f deg\n\n", maxerr);
  free(pcm);
  return maxerr <= 2.0f ? 0 : 1;
}

/* Minimal reader for 16-bit PCM WAV */

static int16_t *read_wav(const char *path, int *fs, int *ch, int *frames)
{
  FILE *fp = fopen(path, "rb");
  if (!fp)
    {
      return NULL;
    }

  char id[4];
  unsigned int sz;
  fseek(fp, 12, SEEK_SET);
  int16_t *data = NULL;
  while (fread(id, 1, 4, fp) == 4 && fread(&sz, 4, 1, fp) == 1)
    {
      if (!memcmp(id, "fmt ", 4))
        {
          unsigned short fmt[8];
          fread(fmt, 1, 16, fp);
          *ch = fmt[1];
          *fs = fmt[2] | (fmt[3] << 16);
          fseek(fp, sz - 16, SEEK_CUR);
        }
      else if (!memcmp(id, "data", 4))
        {
          data = (int16_t *)malloc(sz);
          *frames = fread(data, 1, sz, fp) / 2 / *ch;
          break;
        }
      else
        {
          fseek(fp, sz, SEEK_CUR);
        }
    }

  fclose(fp);
  return data;
}

static int from_wav(const char *path, int ch0, int nch, float spacing,
                    float f0, float fd, float c)
{
  int fs = 0, ch = 0, frames = 0;
  int16_t *pcm = read_wav(path, &fs, &ch, &frames);
  if (!pcm)
    {
      printf("cannot read %s\n", path);
      return 1;
    }

  struct music_config cfg;
  music_doa::default_config(&cfg);
  cfg.fs = fs;
  cfg.nch = nch;
  cfg.spacing = spacing;
  cfg.f0 = f0;
  cfg.fd = fd;
  cfg.c = c;
  cfg.seg = fs / 10;
  cfg.block = cfg.seg / 4;
  cfg.hop = cfg.block / 2;

  music_doa doa;
  doa.init(&cfg);

  int step = cfg.seg / 2;
  double sum = 0.0;
  int cnt = 0;
  for (int s = 0; s + cfg.seg <= frames; s += step)
    {
      struct music_result r;
      doa.estimate(&pcm[s * ch], ch, ch0, &r);
      if (r.valid)
        {
          printf("%.3f,%.1f,%.1f,%.1f\n", (double)(s + cfg.seg) / fs,
                 r.angle_deg, r.level_db, r.peak_ratio);
          sum += r.angle_deg;
          cnt++;
        }
      else
        {
          printf("%.3f,nan,%.1f,0\n", (double)(s + cfg.seg) / fs, r.level_db);
        }
    }

  fprintf(stderr, "%s: %d segments, mean angle %.3f deg\n", path, cnt,
          cnt ? sum / cnt : 0.0);
  free(pcm);
  return 0;
}

int main(int argc, char *argv[])
{
  if (argc >= 2)
    {
      /* file.wav [ch0] [nch] [spacing] [f0] [fd] [c] : same options as music_doa */
      return from_wav(argv[1], argc > 2 ? atoi(argv[2]) : 0,
                      argc > 3 ? atoi(argv[3]) : 2,
                      argc > 4 ? atof(argv[4]) : 0.17f,
                      argc > 5 ? atof(argv[5]) : 400.0f,
                      argc > 6 ? atof(argv[6]) : 10.0f,
                      argc > 7 ? atof(argv[7]) : 340.0f);
    }

  int fail = 0;
  fail |= synthetic(4, 0.17f, 20.0f);
  fail |= synthetic(4, 0.17f, 0.0f);
  fail |= synthetic(2, 0.17f, 20.0f);
  printf(fail ? "RESULT: FAIL\n" : "RESULT: PASS\n");
  return fail;
}
