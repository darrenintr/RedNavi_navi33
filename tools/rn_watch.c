// Watches spots of the picture of the system and counts how often they change: the system paints its desktop on damage, and
// this says how often it paints where. The pixels are read through the user client of the probe, because the window the CPU has
// into the VRAM of the card is cached.
//
//   clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 tools/rn_watch.c -framework IOKit -o build/rn_watch
//   ./build/rn_watch [milliseconds] [pitch]
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define RN_UC_VRAM_PEEK 18
struct peek { uint64_t offset; uint32_t count; uint32_t pad; };
struct peek_res { uint32_t v[64]; };

struct Spot { const char *name; uint32_t x, y; };

int main(int argc, char **argv)
{
   const int ms = argc > 1 ? atoi(argv[1]) : 2000;
   const uint32_t pitch = argc > 2 ? (uint32_t)atoi(argv[2]) : 7680;
   io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
   io_connect_t c;
   if (!s || IOServiceOpen(s, mach_task_self(), 0, &c) != KERN_SUCCESS) { fprintf(stderr, "cannot open the probe\n"); return 1; }
   const struct Spot spots[] = {
      {"the menu bar        (0, 10)", 960, 10},
      {"the toolbar         (960, 60)", 960, 60},
      {"the chat            (960, 300)", 960, 300},
      {"the file tree       (100, 300)", 100, 300},
      {"the panel on the right (1700, 300)", 1700, 300},
      {"the dock            (960, 1040)", 960, 1040},
   };
   const int n = (int)(sizeof spots / sizeof *spots);
   uint32_t last[8], changes[8];
   double first[8], lastAt[8], gapMin[8], gapMax[8];
   for (int i = 0; i < n; i++) { changes[i] = 0; gapMin[i] = 1e9; gapMax[i] = 0; first[i] = -1; lastAt[i] = -1; }
   struct timespec t0, now;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   int samples = 0;
   for (;;) {
      clock_gettime(CLOCK_MONOTONIC, &now);
      const double t = (now.tv_sec - t0.tv_sec) * 1000.0 + (now.tv_nsec - t0.tv_nsec) / 1e6;
      if (t >= ms) break;
      for (int i = 0; i < n; i++) {
         struct peek in = {(uint64_t)spots[i].y * pitch + (uint64_t)spots[i].x * 4, 1, 0};
         struct peek_res res;
         size_t outn = sizeof res;
         if (IOConnectCallStructMethod(c, RN_UC_VRAM_PEEK, &in, sizeof in, &res, &outn) != KERN_SUCCESS) { fprintf(stderr, "peek failed\n"); return 1; }
         if (samples > 0 && res.v[0] != last[i]) {
            if (first[i] < 0) first[i] = t;
            else { const double gap = t - lastAt[i]; if (gap < gapMin[i]) gapMin[i] = gap; if (gap > gapMax[i]) gapMax[i] = gap; }
            changes[i]++;
            lastAt[i] = t;
         }
         last[i] = res.v[0];
      }
      samples++;
      struct timespec ts = {0, 2000000};                  /* 2 ms */
      nanosleep(&ts, NULL);
   }
   printf("%d samples in %d ms\n", samples, ms);
   for (int i = 0; i < n; i++)
      printf("%-36s changed %4d times%s\n", spots[i].name, changes[i],
             changes[i] ? "" : " (it never changed)");
   return 0;
}
