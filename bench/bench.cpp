// Benchmark of rbhash (via bench/intmap.cpppp) against std::map and
// std::unordered_map, for int => int.  Reports nanoseconds per operation.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <unordered_map>
#include <vector>
#include <malloc.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#include <unistd.h>
extern "C" {
#include "intmap.h"
}

static size_t heap_in_use() { return mallinfo2().uordblks; }

struct StdMap {
   static const char *name() { return "std::map"; }
   std::map<int,int> m;
   StdMap(size_t, unsigned) {}
   bool insert(int k, int v) { return m.emplace(k, v).second; }
   int *find(int k) { auto i= m.find(k); return i == m.end()? nullptr : &i->second; }
   bool erase(int k) { return m.erase(k) != 0; }
   size_t bytes(size_t heap_delta) { return heap_delta; }
   void prepare_find() {}
};
struct StdUnordered {
   static const char *name() { return "std::unordered_map"; }
   std::unordered_map<int,int> m;
   StdUnordered(size_t n, unsigned) { m.reserve(n); }
   void prepare_find() {}
   bool insert(int k, int v) { return m.emplace(k, v).second; }
   int *find(int k) { auto i= m.find(k); return i == m.end()? nullptr : &i->second; }
   bool erase(int k) { return m.erase(k) != 0; }
   size_t bytes(size_t heap_delta) { return heap_delta; }
};
// V: 0 = compare inlined, 1 = compare callback,
//    2 = lookups on an interleaved copy of the tree (insert and delete are the same as 0)
template <int V> struct RBHash {
   enum { CB= V == 1, INTERLEAVED= V == 2 };
   static const char *name() { return CB? "rbhash (callback)" : INTERLEAVED? "rbhash (interleaved)" : "rbhash (inlined)"; }
   intmap m;
   intmap_inode *nodes= nullptr;
   RBHash(size_t n, unsigned log2_buckets) { if (!intmap_init(&m, n, log2_buckets)) abort(); }
   ~RBHash() { intmap_free(&m); free(nodes); }
   void prepare_find() { if (INTERLEAVED && !(nodes= intmap_interleave(&m))) abort(); }
   bool insert(int k, int v) { return CB? imcb_insert(&m, k, v) : im_insert(&m, k, v); }
   int *find(int k) { return CB? imcb_find(&m, k) : INTERLEAVED? imi_find(&m, nodes, k) : im_find(&m, k); }
   bool erase(int k) { return CB? imcb_delete(&m, k) : im_delete(&m, k); }
   size_t bytes(size_t) { return intmap_bytes(&m); }
};

struct Result { double ins, hit, miss, del, bytes; double ev[4][5]; };
typedef std::chrono::steady_clock Clock;
static double ns(Clock::time_point a, Clock::time_point b) {
   return std::chrono::duration<double, std::nano>(b - a).count();
}

struct Data { std::vector<int> keys, find_order, miss, del_order; };

// Hardware counters, read in-process with perf_event_open (the same kernel
// facility "perf stat" uses), enabled only around the phase being measured.
// User-space only.
enum { EV_CYCLES, EV_INSTR, EV_BRMISS, EV_L1DMISS, EV_CACHEMISS, N_EV };
enum { PH_INSERT, PH_HIT, PH_MISS, PH_DELETE, N_PHASE };
static int counter_fd= -1;
static bool use_counters= false;
static void counters_open() {
   static const struct { unsigned type; unsigned long long config; } ev[N_EV]= {
      { PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES },
      { PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS },
      { PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES },
      { PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16) },
      { PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES },
   };
   for (int i= 0; i < N_EV; i++) {
      struct perf_event_attr a;
      memset(&a, 0, sizeof a);
      a.size= sizeof a; a.type= ev[i].type; a.config= ev[i].config;
      a.disabled= i == 0; a.exclude_kernel= 1; a.exclude_hv= 1;
      a.read_format= PERF_FORMAT_GROUP;
      int fd= (int) syscall(SYS_perf_event_open, &a, 0, -1, i? counter_fd : -1, 0);
      if (fd < 0) { perror("perf_event_open"); exit(1); }
      if (!i) counter_fd= fd;
   }
   use_counters= true;
}
static inline void counters_start() {
   if (use_counters) { ioctl(counter_fd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP); ioctl(counter_fd, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP); }
}
static inline void counters_stop(double *acc) {
   if (!use_counters) return;
   ioctl(counter_fd, PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
   unsigned long long buf[1 + N_EV];
   if (read(counter_fd, buf, sizeof buf) != (ssize_t) sizeof buf) { perror("read counters"); exit(1); }
   for (int i= 0; i < N_EV; i++) acc[i] += (double) buf[1 + i];
}
#define PHASE(i, code) do { counters_start(); code; counters_stop(r.ev[i]); } while (0)

template <class C> static Result run(Data d, unsigned log2_buckets, int reps, bool reshuffle) {
   std::mt19937 rng(777);
   size_t n= d.keys.size();
   Result best= Result();
   best.ins= best.hit= best.miss= best.del= 1e99;
   for (int p= 0; p < N_PHASE; p++) best.ev[p][EV_CYCLES]= 1e99;
   for (int trial= 0; trial < 5; trial++) {
      Result r= Result();
      long sum= 0;
      for (int rep= 0; rep < reps; rep++) {
         // A different order each repetition, so that the branch predictor
         // cannot learn the sequence when N is small.  (not timed)
         if (reshuffle) std::shuffle(d.keys.begin(), d.keys.end(), rng);
         std::shuffle(d.find_order.begin(), d.find_order.end(), rng);
         std::shuffle(d.miss.begin(), d.miss.end(), rng);
         std::shuffle(d.del_order.begin(), d.del_order.end(), rng);
         size_t heap0= heap_in_use();
         C c(n, log2_buckets);
         auto t0= Clock::now();
         PHASE(PH_INSERT, for (int k : d.keys) sum += c.insert(k, k));
         auto t1= Clock::now();
         r.bytes= (double) c.bytes(heap_in_use() - heap0);
         c.prepare_find(); // not timed
         PHASE(PH_HIT, for (int k : d.find_order) sum += *c.find(k));
         auto t2= Clock::now();
         PHASE(PH_MISS, for (int k : d.miss) sum += c.find(k) != nullptr);
         auto t3= Clock::now();
         PHASE(PH_DELETE, for (int k : d.del_order) sum += c.erase(k));
         auto t4= Clock::now();
         r.ins += ns(t0, t1); r.hit += ns(t1, t2); r.miss += ns(t2, t3); r.del += ns(t3, t4);
      }
      // every insert and erase must succeed, every miss must miss
      long expect= 0; for (int k : d.keys) expect += k;
      if (sum != (long)reps * (expect + 2 * (long) n)) { printf("BUG: %s checksum\n", C::name()); exit(1); }
      double div= (double) reps * n;
      best.ins= std::min(best.ins, r.ins / div); best.hit= std::min(best.hit, r.hit / div);
      best.miss= std::min(best.miss, r.miss / div); best.del= std::min(best.del, r.del / div);
      best.bytes= r.bytes / n;
      // counters: keep each phase from the trial where it used the fewest cycles
      for (int p= 0; p < N_PHASE; p++)
         if (r.ev[p][EV_CYCLES] / div < best.ev[p][EV_CYCLES])
            for (int i= 0; i < N_EV; i++) best.ev[p][i]= r.ev[p][i] / div;
   }
   return best;
}

static Data make_data(size_t n, bool sequential) {
   std::mt19937 rng(12345 + (unsigned) n);
   // 2n distinct keys: the first n are inserted, the rest are the misses
   std::vector<int> all;
   Data d;
   if (sequential) {
      // inserted keys are the even numbers in ascending order; misses are the odd numbers between them
      for (size_t i= 0; i < n; i++) { d.keys.push_back((int)(i*2)); d.miss.push_back((int)(i*2+1)); }
   } else {
      while (all.size() < 2*n) {
         while (all.size() < 2*n + n/8 + 16) all.push_back((int)(rng() >> 1));
         std::sort(all.begin(), all.end()); all.erase(std::unique(all.begin(), all.end()), all.end());
      }
      std::shuffle(all.begin(), all.end(), rng); all.resize(2*n);
      d.keys.assign(all.begin(), all.begin() + n); d.miss.assign(all.begin() + n, all.end());
   }
   d.find_order= d.keys; d.del_order= d.keys;
   return d;
}

// The configurations, by index
static const char *config_name(int cfg) {
   static const char *names[]= { "std::map|tree", "rbhash (inlined)|1 bucket", "rbhash (callback)|1 bucket",
      "std::unordered_map|hash", "rbhash (inlined)|N/8 buckets", "rbhash (inlined)|N buckets", "rbhash (callback)|N buckets",
      "rbhash (interleaved)|1 bucket", "rbhash (interleaved)|N buckets" };
   return cfg >= 0 && cfg < 9? names[cfg] : NULL;
}
static Result run_config(int cfg, const Data &d, bool sequential) {
   size_t n= d.keys.size();
   int reps= (int) std::max<size_t>(1, 2000000 / n);
   unsigned log2n= 0; while (((size_t)1 << log2n) < n) log2n++;
   switch (cfg) {
   case 0: return run<StdMap>(d, 0, reps, !sequential);
   case 1: return run<RBHash<0>>(d, 0, reps, !sequential);
   case 2: return run<RBHash<1>>(d, 0, reps, !sequential);
   case 3: return run<StdUnordered>(d, 0, reps, !sequential);
   case 4: return run<RBHash<0>>(d, log2n > 3? log2n - 3 : 0, reps, !sequential);
   case 5: return run<RBHash<0>>(d, log2n, reps, !sequential);
   case 6: return run<RBHash<1>>(d, log2n, reps, !sequential);
   case 7: return run<RBHash<2>>(d, 0, reps, !sequential);
   default: return run<RBHash<2>>(d, log2n, reps, !sequential);
   }
}

// usage: bench [counters] [cfg=K] [n=N] [sequential]
int main(int argc, char **argv) {
   int only_cfg= -1; size_t only_n= 0;
   for (int i= 1; i < argc; i++) {
      if (!strncmp(argv[i], "cfg=", 4)) only_cfg= atoi(argv[i] + 4);
      if (!strncmp(argv[i], "n=", 2)) only_n= strtoul(argv[i] + 2, NULL, 10);
   }
   bool sequential= argc > 1 && !strcmp(argv[argc-1], "sequential");
   if (argc > 1 && !strcmp(argv[1], "counters")) {
      static const char *phase_name[]= { "insert", "hit", "miss", "delete" };
      counters_open();
      printf("keys: %s.  Hardware counters, user-space only, per operation.  Fewest cycles of 5 trials.\n", sequential? "sequential, inserted in order" : "random");
      printf("%8s  %-20s %-12s %-7s %8s %8s %8s %8s %10s\n", "N", "container", "mode", "phase", "cycles", "instr", "br-miss", "L1d-miss", "cache-miss");
      for (size_t n : { (size_t)100, (size_t)1000, (size_t)10000, (size_t)100000, (size_t)1000000 }) {
         if (only_n && n != only_n) continue;
      Data d= make_data(n, sequential);
         for (int cfg= 0; config_name(cfg); cfg++) {
            if (only_cfg >= 0 && cfg != only_cfg) continue;
            Result r= run_config(cfg, d, sequential);
            std::string name= config_name(cfg);
            size_t bar= name.find('|');
            for (int p= 0; p < N_PHASE; p++)
               printf("%8zu  %-20s %-12s %-7s %8.1f %8.1f %8.3f %8.3f %10.3f\n", n, name.substr(0, bar).c_str(), name.substr(bar+1).c_str(), phase_name[p],
                  r.ev[p][EV_CYCLES], r.ev[p][EV_INSTR], r.ev[p][EV_BRMISS], r.ev[p][EV_L1DMISS], r.ev[p][EV_CACHEMISS]);
            fflush(stdout);
         }
         printf("\n");
      }
      return 0;
   }
   printf("keys: %s.  Best of 5 trials, ns per operation.\n", sequential? "sequential, inserted in order" : "random");
   printf("%8s  %-22s %-12s %7s %7s %7s %7s   %s\n", "N", "container", "mode", "insert", "hit", "miss", "delete", "bytes/elem");
   for (size_t n : { (size_t)100, (size_t)1000, (size_t)10000, (size_t)100000, (size_t)1000000 }) {
      if (only_n && n != only_n) continue;
      Data d= make_data(n, sequential);
      for (int cfg= 0; config_name(cfg); cfg++) {
            if (only_cfg >= 0 && cfg != only_cfg) continue;
         Result r= run_config(cfg, d, sequential);
         std::string name= config_name(cfg);
         size_t bar= name.find('|');
         printf("%8zu  %-22s %-12s %7.1f %7.1f %7.1f %7.1f   %5.1f\n", n, name.substr(0, bar).c_str(), name.substr(bar+1).c_str(), r.ins, r.hit, r.miss, r.del, r.bytes);
         fflush(stdout);
      }
      printf("\n");
   }
   return 0;
}
