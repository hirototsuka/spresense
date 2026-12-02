/****************************************************************************
 * myapps/music_doa/music_doa_main.cxx
 *
 * Real-time MUSIC direction-of-arrival estimation on Spresense.
 *
 *   mic input (audiolite) -> ring buffer -> every seg/2 samples:
 *   MUSIC on the latest seg samples -> one line on the serial console:
 *
 *     DOA,<seq>,<t_ms>,<angle_deg|nan>,<level_dBFS>,<peak_ratio>
 *
 *   t_ms is the end time of the segment counted in audio samples since
 *   start, so it is free from serial/USB latency.
 *   Lines beginning with '#' are information.
 ****************************************************************************/

#include <nuttx/config.h>

#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <audiolite/audiolite.h>

#include "music_core.h"

/****************************************************************************
 * Private Data
 ****************************************************************************/

struct doa_shared
{
  int      rec_ch;     /* interleaved channels delivered by the driver */
  int      seg;        /* frames per estimate                          */
  int      step;       /* frames between estimates (seg / 2)           */
  int16_t *ring;       /* seg frames, circular                         */
  int16_t *work;       /* seg frames, linear copy for the estimator    */
  int      wpos;       /* next write frame in ring                     */
  int      filled;     /* frames written so far (saturates at seg)     */
  int      since;      /* frames since last estimate                   */
  volatile int busy;   /* estimator is using work                      */
  unsigned long total; /* total frames received                        */
  unsigned long work_end;  /* total frames at the end of work segment */
  volatile int overrun;
  sem_t    sem;
};

static struct doa_shared g_sh;

/****************************************************************************
 * Private Classes
 ****************************************************************************/

class doa_listener : public audiolite_eventlistener
{
  public:
    void on_event(int evt, audiolite_component *cmp, unsigned long arg)
    {
      printf("# event %d arg %d\n", evt, (int)arg);
    }
};

/* Receives audio from the input device and hands segments to main(). */

class doa_sink : public audiolite_component
{
  public:
    void on_data()
    {
      audiolite_memapbuf *mem = (audiolite_memapbuf *)pop_data();
      if (!mem)
        {
          return;
        }

      const int16_t *d = (const int16_t *)mem->get_data();
      int ch = g_sh.rec_ch;
      int frames = mem->get_storedsize() / ch / sizeof(int16_t);

      for (int i = 0; i < frames; i++)
        {
          memcpy(&g_sh.ring[g_sh.wpos * ch], &d[i * ch],
                 sizeof(int16_t) * ch);
          g_sh.wpos = (g_sh.wpos + 1) % g_sh.seg;
          g_sh.total++;
          if (g_sh.filled < g_sh.seg)
            {
              g_sh.filled++;
            }

          if (g_sh.filled == g_sh.seg && ++g_sh.since >= g_sh.step)
            {
              g_sh.since = 0;
              if (g_sh.busy)
                {
                  g_sh.overrun++;            /* estimator too slow */
                }
              else
                {
                  int tail = g_sh.seg - g_sh.wpos;   /* oldest first */
                  memcpy(g_sh.work, &g_sh.ring[g_sh.wpos * ch],
                         sizeof(int16_t) * ch * tail);
                  memcpy(&g_sh.work[tail * ch], g_sh.ring,
                         sizeof(int16_t) * ch * g_sh.wpos);
                  g_sh.work_end = g_sh.total;
                  g_sh.busy = 1;
                  sem_post(&g_sh.sem);
                }
            }
        }

      mem->release();
    }
};

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void usage(const char *prog)
{
  printf("Usage: %s [options]\n"
         "  -n <nch>     mics in the array (default 4)\n"
         "  -C <rec_ch>  channels to record (default = nch)\n"
         "  -o <offset>  first channel of the array (default 0)\n"
         "  -d <m>       mic spacing [m] (default 0.17)\n"
         "  -f <Hz>      center frequency (default 400)\n"
         "  -w <Hz>      half bandwidth (default 10)\n"
         "  -c <m/s>     speed of sound (default 340)\n"
         "  -l <dBFS>    minimum level for an estimate (default -70)\n"
         "  -t <sec>     run time, 0 = forever (default 0)\n",
         prog);
}

static unsigned long now_us(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000ul + ts.tv_nsec / 1000;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

extern "C" int main(int argc, FAR char *argv[])
{
  struct music_config cfg;
  music_doa::default_config(&cfg);
  cfg.min_level_db = -70.0f;
  int rec_ch = 0;
  int offset = 0;
  int run_sec = 0;

  int opt;
  while ((opt = getopt(argc, argv, "n:C:o:d:f:w:c:l:t:h")) != -1)
    {
      switch (opt)
        {
          case 'n': cfg.nch = atoi(optarg); break;
          case 'C': rec_ch = atoi(optarg); break;
          case 'o': offset = atoi(optarg); break;
          case 'd': cfg.spacing = atof(optarg); break;
          case 'f': cfg.f0 = atof(optarg); break;
          case 'w': cfg.fd = atof(optarg); break;
          case 'c': cfg.c = atof(optarg); break;
          case 'l': cfg.min_level_db = atof(optarg); break;
          case 't': run_sec = atoi(optarg); break;
          default:  usage(argv[0]); return opt == 'h' ? 0 : -1;
        }
    }

  if (rec_ch <= 0)
    {
      rec_ch = cfg.nch;
    }

  if (offset + cfg.nch > rec_ch)
    {
      printf("# error: offset + nch > rec_ch\n");
      return -1;
    }

  music_doa doa;
  if (doa.init(&cfg) != 0)
    {
      printf("# error: invalid MUSIC configuration\n");
      return -1;
    }

  memset(&g_sh, 0, sizeof(g_sh));
  g_sh.rec_ch = rec_ch;
  g_sh.seg = cfg.seg;
  g_sh.step = cfg.seg / 2;
  g_sh.ring = (int16_t *)malloc(sizeof(int16_t) * rec_ch * cfg.seg);
  g_sh.work = (int16_t *)malloc(sizeof(int16_t) * rec_ch * cfg.seg);
  if (!g_sh.ring || !g_sh.work)
    {
      printf("# error: no memory\n");
      free(g_sh.ring);
      free(g_sh.work);
      return -1;
    }

  sem_init(&g_sh.sem, 0, 0);

  doa_listener lsn;
  audiolite_mempoolapbuf *mempool = new audiolite_mempoolapbuf;
  audiolite_inputcomp *aindev = new audiolite_inputcomp;
  doa_sink *sink = new doa_sink;

  /* (fs, bitwidth, channels) - see al_evthandler.h */

  audiolite_set_systemparam(cfg.fs, 16, rec_ch);
  audiolite_set_evtlistener(&lsn);
  mempool->create_instance(1024 * rec_ch * sizeof(int16_t), 8);
  aindev->set_mempool(mempool);
  aindev->bind(sink);

  printf("# music_doa fs=%d rec_ch=%d nch=%d offset=%d spacing=%.3f "
         "f0=%.1f fd=%.1f c=%.1f seg=%d step=%d\n",
         cfg.fs, rec_ch, cfg.nch, offset, cfg.spacing, cfg.f0, cfg.fd,
         cfg.c, cfg.seg, g_sh.step);
  printf("# format: DOA,seq,t_ms,angle_deg,level_dBFS,peak_ratio\n");
  fflush(stdout);

  int ret = aindev->start();
  if (ret != OK)
    {
      printf("# error: start %d\n", ret);
    }
  else
    {
      unsigned long t0 = now_us();
      unsigned long seq = 0;
      unsigned long max_us = 0;
      int last_overrun = 0;

      while (run_sec == 0 || now_us() - t0 < (unsigned long)run_sec * 1000000ul)
        {
          struct timespec ts;
          clock_gettime(CLOCK_REALTIME, &ts);
          ts.tv_sec += 1;
          if (sem_timedwait(&g_sh.sem, &ts) != 0)
            {
              continue;
            }

          struct music_result r;
          unsigned long c0 = now_us();
          doa.estimate(g_sh.work, rec_ch, offset, &r);
          unsigned long dt = now_us() - c0;
          unsigned long t_ms = g_sh.work_end * 1000ul / cfg.fs;
          g_sh.busy = 0;

          if (dt > max_us)
            {
              max_us = dt;
            }

          if (r.valid)
            {
              printf("DOA,%lu,%lu,%.1f,%.1f,%.1f\n", seq, t_ms,
                     r.angle_deg, r.level_db, r.peak_ratio);
            }
          else
            {
              printf("DOA,%lu,%lu,nan,%.1f,0\n", seq, t_ms, r.level_db);
            }

          if (++seq % 100 == 0 || g_sh.overrun != last_overrun)
            {
              last_overrun = g_sh.overrun;
              printf("# stat seq=%lu compute_max_us=%lu overrun=%d\n",
                     seq, max_us, g_sh.overrun);
            }

          fflush(stdout);
        }

      aindev->stop();
    }

  aindev->unbindall();
  delete aindev;
  delete sink;
  delete mempool;
  audiolite_eventdestroy();
  sem_destroy(&g_sh.sem);
  free(g_sh.ring);
  free(g_sh.work);
  printf("# music_doa end\n");
  return 0;
}
