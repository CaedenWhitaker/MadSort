// Per-worker counters. Intervals are exclusive within a worker. Worker time
// sums across parallel lanes and cannot be added to elapsed time or AC energy.
#include <ctime>
#include <immintrin.h>
namespace cost {
enum Stage { input, route, scratch, load, order, gather, write, count };
constexpr const char *names[] = {"input","route","scratch","load","order","gather","write"};
struct Sample {
    uint64_t wall=0, cpu=0, calls=0, max_wall=0, slow=0, slow_ns=0;
    void add(uint64_t w, uint64_t c) {
        wall+=w; cpu+=c; ++calls; max_wall=max(max_wall,w);
        if(w>=1000000) {++slow; slow_ns+=w;}
    }
    void combine(const Sample &s) {
        wall+=s.wall; cpu+=s.cpu; calls+=s.calls; max_wall=max(max_wall,s.max_wall);
        slow+=s.slow; slow_ns+=s.slow_ns;
    }
};
struct alignas(64) Lane { Sample phase[count]; };
static Lane lanes[256];
static bool enabled=false, seven=false;
static unsigned ranges=0;
inline uint64_t ns(clockid_t id) {
    timespec t{};
    if(clock_gettime(id,&t)) throw runtime_error("clock failure");
    return t.tv_sec*1000000000ULL+t.tv_nsec;
}
struct Timer {
    uint64_t w=0,c=0;
    void start() {
        if(enabled) {w=ns(CLOCK_MONOTONIC); c=ns(CLOCK_THREAD_CPUTIME_ID);}
    }
    Timer(){start();}
    void end(Stage s) {
        if(!enabled)return;
        uint64_t cpu=ns(CLOCK_THREAD_CPUTIME_ID)-c, wall=ns(CLOCK_MONOTONIC)-w;
        lanes[omp_get_thread_num()].phase[s].add(wall,cpu);
    }
    void next(Stage s){end(s);start();}
};
void report() {
    if(!enabled)return;
    Sample sums[count]{};
    for(auto &lane:lanes)
        for(int i=0;i<count;++i) sums[i].combine(lane.phase[i]);
    // Route was timed around the worker loop. Subtract the enclosed writes.
    sums[route].wall-=sums[scratch].wall;
    sums[route].cpu-=sums[scratch].cpu;
    sums[route].max_wall=sums[route].slow=sums[route].slow_ns=0;
    for(int i=0;i<count;++i) {
        auto &s=sums[i];
        fprintf(stderr,"COST %s %lu %lu %lu %lu %lu %lu\n",names[i],s.calls,s.wall,s.cpu,s.max_wall,s.slow,s.slow_ns);
    }
}
}
