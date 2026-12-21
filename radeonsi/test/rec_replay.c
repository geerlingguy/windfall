// SPDX-License-Identifier: MIT
/* rec_replay: feeds a recording of the plug-in's commands to a running malum_gpud, like replay_rec.py with INJECT=0
 * and no frames kept, for machines without Python (macOS). Run the daemon with MALUM_GPU_DUMP=N:DIR to compare its
 * textures with another renderer's (test/cmptex.py).
 * usage: rec_replay RECORDING FIFO_PREFIX [WARM_SECONDS]   e.g. rec_replay rec.bin /private/tmp/malum-gpu 45 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int req, rep;

static int send_all(const void *p, size_t n)
{
   for (const uint8_t *b = p; n;) {
      const long w = write(req, b, n);
      if (w < 0 && errno == EAGAIN) { /* a blocked FIFO writer here can miss its wakeup for good: wait a little, retry */
         struct pollfd pf = {.fd = req, .events = POLLOUT};
         poll(&pf, 1, 20);
         continue;
      }
      if (w <= 0)
         return -1;
      b += w, n -= (size_t)w;
   }
   return 0;
}

static unsigned read_tries = 2000; /* x 10 ms */

static int read_all(void *p, size_t n)
{
   unsigned tries = 0;
   for (uint8_t *b = p; n;) {
      const long r = read(rep, b, n);
      if ((r < 0 && errno == EAGAIN) || (r == 0 && tries++ < read_tries)) { /* poll, not sleep in read(); 0: no writer yet */
         struct pollfd pf = {.fd = rep, .events = POLLIN};
         if (poll(&pf, 1, 10) != 0)
            usleep(10000); /* POLLHUP comes at once while the daemon has no writer open */
         continue;
      }
      if (r <= 0)
         return -1;
      b += r, n -= (size_t)r;
   }
   return 0;
}

/* a header, then as many bytes as it says: the reply grew a field on the Astra (mg_reply.slot) */
static int reply(void)
{
   uint32_t h[4];
   uint8_t b[256];
   if (read_all(h, sizeof h) || h[2] > sizeof b)
      return -1;
   return read_all(b, h[2]);
}

/* As the plug-in does: the reply reader first, neither open blocking, and a new try every 0.5 s until the daemon
 * answers a hello. One try that waits can wait for good: on macOS here a FIFO open or write was never woken. */
static int connect_daemon(const char *prefix, const uint32_t *hello, const void *body)
{
   char path[512];
   signal(SIGPIPE, SIG_IGN);
   for (int i = 0; i < 240; i++, usleep(500000)) {
      snprintf(path, sizeof path, "%s.rep", prefix);
      rep = open(path, O_RDONLY | O_NONBLOCK);
      snprintf(path, sizeof path, "%s.req", prefix);
      req = open(path, O_WRONLY | O_NONBLOCK);
      read_tries = 100;
      if (rep >= 0 && req >= 0 && !send_all(hello, 16) && !send_all(body, hello[2]) && !reply()) {
         read_tries = 2000;
         return 0;
      }
      if (rep >= 0)
         close(rep);
      if (req >= 0)
         close(req);
   }
   return -1;
}

int main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: rec_replay RECORDING FIFO_PREFIX [WARM_SECONDS]\n");
      return 2;
   }
   const unsigned warm = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : 20;
   const int rec = open(argv[1], O_RDONLY);
   if (rec < 0) {
      fprintf(stderr, "cannot open %s\n", argv[1]);
      return 1;
   }
   static uint8_t buf[64u << 20];
   unsigned presents = 0, records = 0;
   int hello = 0;
   for (;;) {
      uint32_t h[4];
      if (read(rec, h, sizeof h) != (long)sizeof h)
         break;
      if (h[2] > sizeof buf) {
         fprintf(stderr, "record %u: %u bytes, too long\n", records, h[2]);
         return 1;
      }
      size_t got = 0;
      while (got < h[2]) {
         const long r = read(rec, buf + got, h[2] - got);
         if (r <= 0)
            break;
         got += (size_t)r;
      }
      if (got < h[2])
         break;
      records++;
      if (h[1] == 1) {
         if (!hello && connect_daemon(argv[2], h, buf)) {
            fprintf(stderr, "no answer from the daemon at %s\n", argv[2]);
            return 1;
         }
         hello = 1;
         sleep(warm);
         continue;
      }
      if (send_all(h, sizeof h) || send_all(buf, h[2])) {
         fprintf(stderr, "the daemon went away at record %u\n", records);
         return 1;
      }
      if (h[1] == 5) {
         if (reply()) {
            fprintf(stderr, "no reply to present %u\n", presents + 1);
            return 1;
         }
         presents++;
      }
   }
   printf("replayed %u records, %u presents\n", records, presents);
   return 0;
}
