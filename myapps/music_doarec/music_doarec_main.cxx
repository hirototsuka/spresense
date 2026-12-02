/****************************************************************************
 * myapps/music_doarec/music_doarec_main.cxx
 *
 * music_doa + WAV recording.
 *
 *   mic input (audiolite) -+-> ring buffer -> MUSIC -> DOA lines (serial)
 *                          +-> record ring -> writer thread -> WAV on SD
 *
 *   Same DOA output as music_doa:
 *     DOA,<seq>,<t_ms>,<angle_deg|nan>,<level_dBFS>,<peak_ratio>
 *   t_ms counts audio samples from the first sample, and the WAV file
 *   starts at the same first sample, so t_ms is also the time in the WAV.
 *
 *   Stop: send 'q' on the console (or -t <sec>).  The WAV header is
 *   rewritten and the file is synced every second, so even a board reset
 *   keeps everything up to about one second before it.
 ****************************************************************************/

#include <nuttx/config.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <audiolite/audiolite.h>

#include "music_core.h"

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#define REC_CHUNK      (32 * 1024)   /* bytes per write() to the SD card */
#define REC_SYNC_US    (1000000ul)   /* header update + fsync interval  */

namespace
{

/****************************************************************************
 * Private Data
 ****************************************************************************/

struct doarec_shared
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

/* Single producer (audio sink) / single consumer (writer thread).
 * Counters are byte totals; size is a power of two so that
 * (count % size) stays correct when the 32-bit counters wrap.
 */

struct rec_shared
{
  uint8_t          *buf;
  uint32_t          size;
  volatile uint32_t wcnt;      /* bytes put by the sink          */
  volatile uint32_t rcnt;      /* bytes taken by the writer      */
  volatile uint32_t dropped;   /* bytes lost because buf was full */
  volatile int      stop;
  int               fd;
  uint32_t          data_bytes;
  int               err;
  sem_t             sem;
};

static struct doarec_shared g_sh;
static struct rec_shared g_rec;
static volatile int g_quit;

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static unsigned long now_us(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000ul + ts.tv_nsec / 1000;
}

static void put_le32(uint8_t *p, uint32_t v)
{
  p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static void put_le16(uint8_t *p, uint16_t v)
{
  p[0] = v; p[1] = v >> 8;
}

static int wav_header(int fd, int fs, int ch, uint32_t data_bytes)
{
  uint8_t h[44];
  memcpy(h, "RIFF", 4);
  put_le32(h + 4, 36 + data_bytes);
  memcpy(h + 8, "WAVEfmt ", 8);
  put_le32(h + 16, 16);
  put_le16(h + 20, 1);                       /* PCM */
  put_le16(h + 22, ch);
  put_le32(h + 24, fs);
  put_le32(h + 28, fs * ch * 2);
  put_le16(h + 32, ch * 2);
  put_le16(h + 34, 16);
  memcpy(h + 36, "data", 4);
  put_le32(h + 40, data_bytes);

  if (lseek(fd, 0, SEEK_SET) != 0 || write(fd, h, 44) != 44)
    {
      return -1;
    }

  return 0;
}

static void rec_put(const void *src, uint32_t n)
{
  if (!g_rec.buf)
    {
      return;
    }

  uint32_t used = g_rec.wcnt - g_rec.rcnt;
  if (n > g_rec.size - used)
    {
      g_rec.dropped += n;                 /* SD too slow: lose this block */
      return;
    }

  uint32_t pos = g_rec.wcnt & (g_rec.size - 1);
  uint32_t first = g_rec.size - pos;
  if (first > n)
    {
      first = n;
    }

  memcpy(g_rec.buf + pos, src, first);
  memcpy(g_rec.buf, (const uint8_t *)src + first, n - first);
  g_rec.wcnt += n;

  if (g_rec.wcnt - g_rec.rcnt >= REC_CHUNK)
    {
      sem_post(&g_rec.sem);
    }
}

static void *rec_thread(void *arg)
{
  int fs = ((int *)arg)[0];
  int ch = ((int *)arg)[1];
  unsigned long last_sync = now_us();

  for (; ; )
    {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 200 * 1000 * 1000;
      if (ts.tv_nsec >= 1000000000)
        {
          ts.tv_sec++;
          ts.tv_nsec -= 1000000000;
        }

      sem_timedwait(&g_rec.sem, &ts);
      int stopping = g_rec.stop;

      /* Write out what is in the buffer, REC_CHUNK at a time */

      for (; ; )
        {
          uint32_t avail = g_rec.wcnt - g_rec.rcnt;
          if (avail == 0 || (avail < REC_CHUNK && !stopping))
            {
              break;
            }

          uint32_t pos = g_rec.rcnt & (g_rec.size - 1);
          uint32_t n = avail < REC_CHUNK ? avail : REC_CHUNK;
          if (n > g_rec.size - pos)
            {
              n = g_rec.size - pos;
            }

          if (!g_rec.err)
            {
              ssize_t w = write(g_rec.fd, g_rec.buf + pos, n);
              if (w != (ssize_t)n)
                {
                  g_rec.err = 1;
                }
              else
                {
                  g_rec.data_bytes += n;
                }
            }

          g_rec.rcnt += n;
        }

      if (!g_rec.err && (stopping || now_us() - last_sync >= REC_SYNC_US))
        {
          last_sync = now_us();
          if (wav_header(g_rec.fd, fs, ch, g_rec.data_bytes) != 0 ||
              lseek(g_rec.fd, 0, SEEK_END) < 0)
            {
              g_rec.err = 1;
            }

          fsync(g_rec.fd);
        }

      if (stopping)
        {
          break;
        }
    }

  return NULL;
}

/* 'q' on the console stops the program */

static void *key_thread(void *arg)
{
  while (!g_quit)
    {
      struct pollfd pfd;
      pfd.fd = STDIN_FILENO;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if (poll(&pfd, 1, 200) > 0 && (pfd.revents & POLLIN))
        {
          char c;
          if (read(STDIN_FILENO, &c, 1) == 1 && (c == 'q' || c == 'Q'))
            {
              g_quit = 1;
            }
        }
    }

  return NULL;
}

/****************************************************************************
 * Private Classes
 ****************************************************************************/

class doarec_listener : public audiolite_eventlistener
{
  public:
    void on_event(int evt, audiolite_component *cmp, unsigned long arg)
    {
      printf("# event %d arg %d\n", evt, (int)arg);
    }
};

class doarec_sink : public audiolite_component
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

      rec_put(d, frames * ch * sizeof(int16_t));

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
                  g_sh.overrun++;
                }
              else
                {
                  int tail = g_sh.seg - g_sh.wpos;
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

static void usage(const char *prog)
{
  printf("Usage: %s [options]\n"
         "  -r <file>    record all channels to this WAV file\n"
         "               (e.g. /mnt/sd0/rec01.wav; omit = no recording)\n"
         "  -n <nch>     mics in the array (default 4)\n"
         "  -C <rec_ch>  channels to record (default = nch)\n"
         "  -o <offset>  first channel of the array (default 0)\n"
         "  -d <m>       mic spacing [m] (default 0.17)\n"
         "  -f <Hz>      center frequency (default 400)\n"
         "  -w <Hz>      half bandwidth (default 10)\n"
         "  -c <m/s>     speed of sound (default 340)\n"
         "  -l <dBFS>    minimum level for an estimate (default -70)\n"
         "  -t <sec>     run time, 0 = until 'q' (default 0)\n"
         "  Press q to stop.\n",
         prog);
}

}  /* namespace */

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
  const char *rec_path = NULL;

  optind = 1;
  int opt;
  while ((opt = getopt(argc, argv, "r:n:C:o:d:f:w:c:l:t:h")) != -1)
    {
      switch (opt)
        {
          case 'r': rec_path = optarg; break;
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
  memset(&g_rec, 0, sizeof(g_rec));
  g_rec.fd = -1;
  g_quit = 0;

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

  /* Recording: open the file and get the biggest buffer we can */

  int rec_arg[2] = { cfg.fs, rec_ch };
  pthread_t rec_tid;
  int rec_on = 0;
  if (rec_path)
    {
      g_rec.fd = open(rec_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
      if (g_rec.fd < 0)
        {
          printf("# error: cannot open %s (is the SD card in?)\n", rec_path);
          free(g_sh.ring);
          free(g_sh.work);
          return -1;
        }

      for (uint32_t sz = 256 * 1024; sz >= 32 * 1024 && !g_rec.buf; sz /= 2)
        {
          g_rec.buf = (uint8_t *)malloc(sz);
          g_rec.size = g_rec.buf ? sz : 0;
        }

      if (!g_rec.buf || wav_header(g_rec.fd, cfg.fs, rec_ch, 0) != 0)
        {
          printf("# error: recording setup failed\n");
          close(g_rec.fd);
          free(g_rec.buf);
          free(g_sh.ring);
          free(g_sh.work);
          return -1;
        }

      sem_init(&g_rec.sem, 0, 0);
      pthread_attr_t attr;
      pthread_attr_init(&attr);
      pthread_attr_setstacksize(&attr, 2048);
      pthread_create(&rec_tid, &attr, rec_thread, rec_arg);
      rec_on = 1;
    }

  sem_init(&g_sh.sem, 0, 0);

  pthread_t key_tid;
  pthread_attr_t kattr;
  pthread_attr_init(&kattr);
  pthread_attr_setstacksize(&kattr, 1024);
  pthread_create(&key_tid, &kattr, key_thread, NULL);

  doarec_listener lsn;
  audiolite_mempoolapbuf *mempool = new audiolite_mempoolapbuf;
  audiolite_inputcomp *aindev = new audiolite_inputcomp;
  doarec_sink *sink = new doarec_sink;

  audiolite_set_systemparam(cfg.fs, 16, rec_ch);
  audiolite_set_evtlistener(&lsn);
  mempool->create_instance(1024 * rec_ch * sizeof(int16_t), 8);
  aindev->set_mempool(mempool);
  aindev->bind(sink);

  printf("# music_doa fs=%d rec_ch=%d nch=%d offset=%d spacing=%.3f "
         "f0=%.1f fd=%.1f c=%.1f seg=%d step=%d\n",
         cfg.fs, rec_ch, cfg.nch, offset, cfg.spacing, cfg.f0, cfg.fd,
         cfg.c, cfg.seg, g_sh.step);
  if (rec_on)
    {
      printf("# rec %s (%d ch, %d Hz, 16 bit, buffer %lu kB)\n",
             rec_path, rec_ch, cfg.fs, (unsigned long)g_rec.size / 1024);
    }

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
      uint32_t last_drop = 0;

      while (!g_quit &&
             (run_sec == 0 ||
              now_us() - t0 < (unsigned long)run_sec * 1000000ul))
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

          if (++seq % 100 == 0 || g_sh.overrun != last_overrun ||
              g_rec.dropped != last_drop)
            {
              last_overrun = g_sh.overrun;
              last_drop = g_rec.dropped;
              printf("# stat seq=%lu compute_max_us=%lu overrun=%d "
                     "rec_kB=%lu rec_drop_bytes=%lu rec_err=%d\n",
                     seq, max_us, g_sh.overrun,
                     (unsigned long)g_rec.data_bytes / 1024,
                     (unsigned long)g_rec.dropped, g_rec.err);
            }

          fflush(stdout);
        }

      aindev->stop();
    }

  g_quit = 1;
  pthread_join(key_tid, NULL);

  if (rec_on)
    {
      g_rec.stop = 1;
      sem_post(&g_rec.sem);
      pthread_join(rec_tid, NULL);
      close(g_rec.fd);
      printf("# rec end %s %lu bytes (%.1f s) drop=%lu err=%d\n",
             rec_path, (unsigned long)g_rec.data_bytes,
             g_rec.data_bytes / (2.0 * rec_ch * cfg.fs),
             (unsigned long)g_rec.dropped, g_rec.err);
      sem_destroy(&g_rec.sem);
      free(g_rec.buf);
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
  fflush(stdout);
  return 0;
}
