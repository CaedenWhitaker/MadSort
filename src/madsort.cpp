#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include "options.hpp"
#include <memory>
#include <numeric>
#include <omp.h>
#include <stdexcept>
#include <system_error>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

#include "x86simdsort-static-incl.h"
using namespace std;
struct Buffer {
    unsigned char *base = nullptr;
    size_t len = 0;
    explicit Buffer(size_t n = 0) : len(n) {
        if (!n)
            return;
        void *p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            throw bad_alloc();
        base = static_cast<unsigned char *>(p);
        madvise(p, n, MADV_HUGEPAGE);
    }
    Buffer(Buffer &&other) noexcept : base(other.base), len(other.len) {
        other.base = nullptr;
    }
    Buffer(const Buffer &) = delete;
    ~Buffer() {
        reset();
    }
    void reset() {
        if (base)
            munmap(base, len);
        base = nullptr;
    }
    unsigned char *get() {
        return base;
    }
};
using Bytes = vector<unsigned char>;
using Byte = unsigned char;
using Clock = chrono::steady_clock;
constexpr size_t MiB = 1 << 20;

#include "io.hpp"
#include "cost.hpp"
template <class F> void parallel(size_t jobs, int threads, F fn) {
    exception_ptr error;
    atomic<bool> stopped = false;
#pragma omp parallel for num_threads(threads) schedule(dynamic, 1)
    for (size_t i = 0; i < jobs; ++i) {
        if (stopped.load(memory_order_relaxed))
            continue;
        try {
            fn(i, omp_get_thread_num());
        } catch (...) {
            if (!stopped.exchange(true))
                error = current_exception();
        }
    }
    if (error)
        rethrow_exception(error);
}
struct Format {
    size_t width, key;
    uint64_t prefix(const Byte *p) const {
        uint64_t v = 0;
        memcpy(&v, p, min(key, size_t(8)));
        if constexpr (endian::native == endian::little)
            v = __builtin_bswap64(v);
        return v;
    }
    bool less(const Byte *x, const Byte *y) const {
        return memcmp(x, y, key) < 0;
    }
};
struct Item {
    uint64_t prefix;
    size_t index;
};
struct Extent {
    int fd;
    size_t offset, count;
    const Byte *resident;
    bool direct = false;
};
struct Partition {
    vector<Extent> extents;
    size_t count = 0;
};
struct Plan {
    Format format;
    size_t buckets;
    bool indy;
    Bytes splitters;
    vector<uint64_t> leading;
    // Equal-size strata over the single logical input. Sampling is timed.
    void sample(int fd, size_t count) {
        if (indy || !count)
            return;
        const size_t size = min(count, buckets * 64);
        const auto [width, key] = format;
        Bytes keys(size * key);
        vector<size_t> order(size);
        // Read equally sized windows spread across the file. Queue the
        // independent reads together to avoid a latency per sampled key.
        size_t window = (size % 64 == 0 ? 64 : 1);
        size_t windows = size / window;
        parallel(windows, min(16, omp_get_max_threads()), [&](size_t j, int) {
            Bytes data(window * width);
            size_t r = (static_cast<__uint128_t>(2 * j + 1) * count) / (2 * windows) - window / 2;
            transfer(fd, data.data(), data.size(), r * width, false);
            for (size_t k = 0; k < window; ++k) {
                size_t i = j * window + k;
                memcpy(keys.data() + i * key, data.data() + k * width, key);
                order[i] = i;
            }
        });
        sort(order.begin(), order.end(), [&](size_t x, size_t y) {
            return format.less(keys.data() + x * key, keys.data() + y * key);
        });
        splitters.resize((buckets - 1) * key);
        for (size_t b = 1; b < buckets; ++b) {
            auto *split = splitters.data() + (b - 1) * key;
            memcpy(split, keys.data() + order[b * size / buckets] * key, key);
            leading.push_back(format.prefix(split));
        }
    }
    size_t assign(const Byte *r) const {
        if (indy) {
            unsigned a = unsigned(r[0]) - 32, b = unsigned(r[1]) - 32;
            if (a >= 95 || b >= 95)
                throw runtime_error("Indy expects gensort -a");
            return (a * 95 + b) * buckets / 9025;
        }
        auto k = format.prefix(r);
        size_t low = 0, high = buckets - 1;
        while (low < high) {
            size_t mid = (low + high) / 2;
            bool left = k < leading[mid] ||
                        (k == leading[mid] && format.less(r, splitters.data() + mid * format.key));
            if (left)
                high = mid;
            else
                low = mid + 1;
        }
        return low;
    }
};
#include "writes.hpp"
struct Shard {
    File scratch;
    vector<Partition> parts;
    vector<size_t> fill;
    size_t offset = 0, capacity, width;
    bool direct;
    Buffer input, staging, retained;
    unique_ptr<WritePool> writes;
    vector<Byte *> targets;
    vector<uint8_t> in_ram;
    size_t allocated = 0;
    void reserve_packet(size_t b) {
        size_t bytes = capacity * width;
        in_ram[b] = (remaining >= bytes);
        if (in_ram[b]) {
            targets[b] = retained.get() + allocated;
            allocated += bytes;
            remaining -= bytes;
        } else
            targets[b] = staging.get() + b * bytes;
    }
    size_t remaining, kept = 0;
    Shard(const string &dir, size_t buckets, size_t records, size_t w, size_t block, size_t retain,
          bool direct_io)
        : scratch(temporary(dir)), parts(buckets), fill(buckets), capacity(records), width(w),
          direct(direct_io), input(block * w + page),
          staging((buckets + ((direct_io && getenv("MADSORT_OVERLAP")) ? WritePool::depth : 0)) * capacity * w + page),
          retained(retain), remaining(retain) {
        if (direct)
            check(fcntl(scratch.fd, F_SETFL, O_DIRECT), "direct scratch");
        // Pass 2 visits extents in range order, which is random in this file.
        posix_fadvise(scratch.fd, 0, 0, POSIX_FADV_RANDOM);
        if (direct && getenv("MADSORT_OVERLAP"))
            writes=make_unique<WritePool>(staging.get()+buckets*capacity*w,capacity*w);
        targets.resize(buckets);
        in_ram.resize(buckets);
        for (size_t b = 0; b < buckets; b++)
            reserve_packet(b);
    }
    void flush(size_t b) {
        if (!fill[b])
            return;
        size_t bytes = fill[b] * width;
        auto *source = targets[b];
        if (in_ram[b]) {
            parts[b].extents.push_back({-1, 0, fill[b], source});
            kept += bytes;
            reserve_packet(b);
        } else {
            size_t physical = direct ? (bytes + page - 1) / page * page : bytes;
            if (physical != bytes)
                memset(source + bytes, 0, physical - bytes);
            cost::Timer t;
            if (writes && fill[b]==capacity)
                targets[b]=writes->replace(scratch.fd,source,offset);
            else
                transfer(scratch.fd, source, physical, offset, true);
            t.end(cost::scratch);
            parts[b].extents.push_back({scratch.fd, offset, fill[b], nullptr, direct});
            offset += physical;
        }
        parts[b].count += fill[b];
        fill[b] = 0;
    }
    template <size_t width_fixed, unsigned lanes>
    size_t interleave(size_t n, const Plan &plan, const Byte *source) {
        size_t i = 0;
        const size_t w = width_fixed ? width_fixed : width;
        for (; i + lanes <= n; i += lanes) {
            uint64_t keys[lanes];
            unsigned lo[lanes] = {};
            for (unsigned k = 0; k < lanes; k++)
                keys[k] = plan.format.prefix(source + (i + k) * w);
            for (unsigned step = plan.buckets / 2; step; step /= 2) {
                for (unsigned k = 0; k < lanes; k++) {
                    size_t mid = lo[k] + step - 1;
                    auto split = plan.leading[mid];
                    bool right = keys[k] >= split;
                    if (keys[k] == split && plan.format.key > 8)
                        right = !plan.format.less(source + (i + k) * w,
                                                  plan.splitters.data() + mid * plan.format.key);
                    lo[k] += right * step;
                }
            }
            for (unsigned k = 0; k < lanes; k++) {
                auto b = lo[k];
                memcpy(targets[b] + fill[b] * w, source + (i + k) * w, w);
                if (++fill[b] == capacity)
                    flush(b);
            }
        }
        return i;
    }
    template <size_t fixed> void route(size_t n, const Plan &plan, const Byte *source) {
        const size_t w = fixed ? fixed : width;

        size_t first = 0;
        if (!plan.indy && has_single_bit(plan.buckets))
            first = interleave<fixed, 8>(n, plan, source);
        for (size_t i = first; i < n; ++i) {
            auto *src = source + i * w;
            size_t b = plan.assign(src);
            memcpy(targets[b] + fill[b] * w, src, w);
            if (++fill[b] == capacity)
                flush(b);
        }
    }
};
// Set before the first parallel region. Immutable for the duration of this sort.
static unsigned read_depth = 32;
static size_t output_bytes = 2 * MiB;
#include "queue.hpp"
#include "output_queue.hpp"
struct Reader {
    const Partition &part;
    size_t width, at = 0, used = 0;
    void read(Byte *target, size_t n) {
        while (n) {
            auto &e = part.extents.at(at);
            size_t take = min(n, e.count - used);
            if (e.resident)
                memcpy(target, e.resident + used * width, take * width);
            else if (e.direct) {
                size_t first = used * width / page * page;
                size_t last = ((used + take) * width + page - 1) / page * page;
                thread_local Bytes buffer;
                buffer.resize(last - first + page);
                auto *base = aligned_at(buffer);
                transfer(e.fd, base, last - first, e.offset + first, false);
                memcpy(target, base + used * width - first, take * width);
            } else
                transfer(e.fd, target, take * width, e.offset + used * width, false);
            n -= take;
            used += take;
            target += take * width;
            if (used == e.count) {
                ++at;
                used = 0;
            }
        }
    }
};
// The three-byte Indy prefix only selects an ordered subrange. Full keys
// break ties. Daytona uses comparisons throughout, including splitters.
struct Finisher {
    Format f;
    bool indy;
    Bytes data, out;
    size_t shift = 0;
    vector<Item> items;
    vector<size_t> starts;
    vector<uint64_t> tags;
    vector<uint32_t> ids;
    // Within an equal three-byte prefix, compare four more bytes in the
    // high word. Low bits identify a record in this bounded range only.
    void order_indy(size_t n) {
        auto record = [&](size_t i) { return data.data() + shift + i * 100; };
        auto prefix = [](const Byte *r) {
            if (unsigned(r[2]) - 32 >= 95)
                throw runtime_error("invalid ASCII key");
            return ((unsigned(r[0]) - 32) * 95 + r[1] - 32) * 95 + r[2] - 32;
        };
        unsigned low = prefix(record(0)), high = low;
        for (size_t i = 1; i < n; ++i) {
            unsigned p = prefix(record(i));
            low = min(low, p);
            high = max(high, p);
        }
        starts.assign(high - low + 1, 0);
        for (size_t i = 0; i < n; ++i)
            ++starts[prefix(record(i)) - low];
        size_t cursor = 0;
        for (auto &end : starts) {
            size_t length = end;
            end = cursor;
            cursor += length;
        }
        tags.resize(n);
        for (size_t i = 0; i < n; ++i) {
            auto *r = record(i);
            uint32_t word;
            memcpy(&word, r + 3, 4);
            if constexpr (endian::native == endian::little)
                word = __builtin_bswap32(word);
            tags[starts[prefix(r) - low]++] = (uint64_t(word) << 32) | i;
        }
        size_t begin = 0;
        for (auto end : starts) {
            if (end - begin > 1)
                x86simdsortStatic::qsort(tags.data() + begin, end - begin);
            else
                sort(tags.begin() + begin, tags.begin() + end);
            while (begin < end) {
                size_t next = begin + 1;
                while (next < end && (tags[begin] >> 32) == (tags[next] >> 32))
                    ++next;
                if (next - begin > 1) {
                    sort(tags.begin() + begin, tags.begin() + next, [&](uint64_t x, uint64_t y) {
                        return memcmp(record(uint32_t(x)) + 7, record(uint32_t(y)) + 7, 3) < 0;
                    });
                }
                begin = next;
            }
        }
    }
    void run(Reader &reader, size_t n, int dest, size_t offset, int direct = -1, OutputQueue *queue = nullptr) {
        cost::Timer t;
        if (direct >= 0 && reader.part.count == n) {
            load_range(reader.part, f.width, data, shift);
        } else {
            shift = 0;
            data.resize(n * f.width);
            reader.read(data.data(), n);
        }
        auto record = [&](size_t i) { return data.data() + shift + i * f.width; };
        t.next(cost::load);
        bool compact = indy && n <= UINT32_MAX && n >= 2048 && f.width == 100;
        // A comparison on the high 40 bits orders unequal prefixes. Every
        // equal-prefix group is then compared on the complete key.
        bool compact40 = n <= 0x1000000 && n > 1;
        // If the sample repeats many prefixes, sort a longer comparison
        // word and its associated index. Full keys still decide ties.
        bool wide = false;
        const bool seven = indy && compact40 && cost::seven && cost::ranges >= 512;
        if (!seven && compact40 && f.key > 5) {
            uint64_t sample[128];
            size_t len = min(n, size_t(128));
            for (size_t i = 0; i < len; i++)
                sample[i] = f.prefix(record(i * n / len)) >> 24;
            sort(sample, sample + len);
            size_t ties = 0;
            for (size_t i = 1; i < len; i++)
                ties += sample[i] == sample[i - 1];
            wide = ties * 32 >= len;
        }
        if (wide) {
            tags.resize(n);
            ids.resize(n);
            for (size_t i = 0; i < n; i++) {
                tags[i] = f.prefix(record(i));
                ids[i] = uint32_t(i);
            }
            x86simdsortStatic::keyvalue_qsort(tags.data(), ids.data(), n);
            if (f.key > 8)
                for (size_t i = 1; i < n; i++) {
                    if (tags[i - 1] != tags[i])
                        continue;
                    size_t first = i - 1;
                    while (i + 1 < n && tags[first] == tags[i + 1])
                        i++;
                    sort(ids.begin() + first, ids.begin() + i + 1,
                         [&](uint32_t a, uint32_t b) { return f.less(record(a), record(b)); });
                }
        } else if (compact40) {
            tags.resize(n);
            if (seven) {
                // ceil(9025 / 512) <= 18 possible two-byte ranks in a range.
                // Store the local rank (5 bits) and five ASCII bytes (35 bits).
                // Position consumes 24 bits. Ties still use all ten key bytes.
                auto rank = [](const Byte *p) { return (p[0]-32)*95u + p[1]-32; };
                unsigned b = rank(record(0))*cost::ranges/9025;
                unsigned base = (b*9025+cost::ranges-1)/cost::ranges;
                uint64_t invalid=0;
                for (size_t i=0; i<n; ++i) {
                    auto *p=record(i);
                    uint64_t v=f.prefix(p);
                    invalid |= v & 0x0000808080808000ULL;
                    uint64_t word=(uint64_t(rank(p)-base)<<35) |
                                  _pext_u64(v,0x00007f7f7f7f7f00ULL);
                    tags[i]=(word<<24)|i;
                }
                if (invalid) throw runtime_error("non-ASCII Indy prefix");
            } else {
                for (size_t i = 0; i < n; i++)
                    tags[i] = (f.prefix(record(i)) & 0xffffffffff000000ULL) | i;
            }
            x86simdsortStatic::qsort(tags.data(), n);
            for (size_t i = 1; i < n; i++) {
                if ((tags[i - 1] >> 24) != (tags[i] >> 24))
                    continue;
                size_t first = i - 1;
                while (i + 1 < n && (tags[first] >> 24) == (tags[i + 1] >> 24))
                    i++;
                if (f.key > 5)
                    sort(tags.begin() + first, tags.begin() + i + 1, [&](uint64_t a, uint64_t b) {
                        return f.less(record(a & 0xffffff), record(b & 0xffffff));
                    });
            }
        } else if (compact) {
            order_indy(n);
        } else {
            items.resize(n);
            for (size_t i = 0; i < n; ++i)
                items[i] = {f.prefix(record(i)), i};
            sort(items.begin(), items.end(), [&](const Item &x, const Item &y) {
                if (x.prefix != y.prefix)
                    return x.prefix < y.prefix;
                return f.key > 8 && memcmp(record(x.index) + 8, record(y.index) + 8, f.key - 8) < 0;
            });
        }
        t.next(cost::order);
        auto index = [&](size_t i) -> size_t {
            if (wide)
                return ids[i];
            if (compact40)
                return tags[i] & 0xffffff;
            return compact ? uint32_t(tags[i]) : items[i].index;
        };
        constexpr size_t distance = 96;
        size_t batch = min(n, output_bytes / f.width);
        if (!queue) out.resize(batch * f.width + page);
        for (size_t i = 0; i < n;) {
            size_t take = min(batch, n - i);
            if (direct >= 0 && take < n - i) {
                size_t unit = page / gcd(page, f.width);
                if (take >= unit)
                    take -= (offset + i + take) % unit;
            }
            size_t pos = (offset + i) * f.width;
            Byte *target = queue ? queue->acquire(pos) : aligned_at(out, pos);
            if (seven && f.width == 100) {
                // A 100-byte record may touch three lines. The last byte is
                // always in bounds, including the last record in the range.
                auto ptr=[&](size_t k) { return data.data()+shift+(tags[k]&0xffffffu)*100; };
                size_t j=0;
                for(;j<take && i+j+distance<n;++j) {
                    auto *future=ptr(i+j+distance);
                    __builtin_prefetch(future,0,3);
                    __builtin_prefetch(future+64,0,3);
                    __builtin_prefetch(future+99,0,3);
                    memcpy(target+j*100,ptr(i+j),100);
                }
                for(;j<take;++j)memcpy(target+j*100,ptr(i+j),100);
            } else for (size_t j = 0; j < take; ++j) {
                if (i + j + distance < n) {
                    auto *p = record(index(i + j + distance));
                    __builtin_prefetch(p, 0, 1);
                    if (f.width > 64)
                        __builtin_prefetch(p + 64, 0, 1);
                }
                auto *src = record(index(i + j));
                if (f.width == 100)
                    memcpy(target + j * 100, src, 100);
                else
                    memcpy(target + j * f.width, src, f.width);
            }
            t.next(cost::gather);
            if (queue) queue->submit(dest, direct, pos, take * f.width);
            else write_range(dest, direct, target, take * f.width, pos);
            t.next(cost::write);
            i += take;
        }
    }
};
// Oversized ranges are still sortable under arbitrarily poor splitters.
// Alternate anonymous files, merging adjacent runs with bounded buffers.
void overflow(const Partition &part, Format f, bool indy, size_t limit, const string &dir,
              int output, size_t output_start, OutputQueue *queue) {
    File first = temporary(dir), second = temporary(dir);
    {
        Reader r{part, f.width};
        Finisher fin{f, indy};
        for (size_t i = 0; i < part.count; i += limit)
            fin.run(r, min(limit, part.count - i), first.fd, i);
    }
    size_t batch = min(MiB, output_bytes) / f.width;
    struct Stream {
        size_t at, end, available = 0, index = 0;
        Bytes buffer;
        Byte *head(int fd, size_t width, size_t batch) {
            if (index == available) {
                if (at == end)
                    return nullptr;
                available = min(batch, end - at);
                index = 0;
                buffer.resize(available * width);
                transfer(fd, buffer.data(), available * width, at * width, false);
                at += available;
            }
            return buffer.data() + index * width;
        }
    };
    Bytes block(batch * f.width);
    for (size_t span = limit; span < part.count; span *= 2) {
        bool last = span * 2 >= part.count;
        for (size_t begin = 0; begin < part.count; begin += 2 * span) {
            size_t middle = min(begin + span, part.count), end = min(begin + 2 * span, part.count);
            Stream a{begin, middle}, b{middle, end};
            size_t pos = begin;
            while (pos < end) {
                size_t take = min(batch, end - pos);
                size_t where = (pos + (last ? output_start : 0)) * f.width;
                Byte *dst = last && queue ? queue->acquire(where) : block.data();
                for (size_t j = 0; j < take; ++j) {
                    auto *left = a.head(first.fd, f.width, batch);
                    auto *right = b.head(first.fd, f.width, batch);
                    bool use_left = !right || (left && !f.less(right, left));
                    memcpy(dst + j * f.width, use_left ? left : right, f.width);
                    ++(use_left ? a : b).index;
                }
                if (last && queue) queue->submit(output, -1, where, take * f.width);
                else transfer(last ? output : second.fd, dst, take * f.width, where, true);
                pos += take;
            }
        }
        swap(first.fd, second.fd);
    }
}
int main(int argc, char **argv) try {
    auto start = Clock::now();
    auto elapsed = [&] { return chrono::duration<double>(Clock::now() - start).count(); };
    const auto args = cli::parse(argc, argv);
    read_depth = args.read_depth;
    output_bytes = 1024 * args.output_kib;
    const bool indy = args.indy, direct = args.direct;
    Format f{args.width, args.key};
    File in(open(args.input.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    struct stat st{};
    check(fstat(in.fd, &st), "stat input");
    require(S_ISREG(st.st_mode), "input must be a regular file");
    require(st.st_size % f.width == 0, "incomplete final record");
    const size_t bytes = st.st_size, n = bytes / f.width;
    const size_t unit = direct ? lcm(page, f.width) : f.width;
    const size_t retain = args.keep * MiB;
    const char *depth_env = getenv("MADSORT_WRITE_DEPTH");
    const size_t depth = depth_env ? cli::number(depth_env, 128) : 0;

    size_t workers = args.workers;
    if (!workers) {
        workers = min({size_t(omp_get_num_procs()), size_t(indy ? 6 : 12),
                       1 + bytes / (16 * MiB)});
    }
    const size_t budget = args.memory ? args.memory * MiB : min(8192 * MiB, workers * 1024 * MiB);
    // A batch is a target. Shrink it first for a deliberately small -m.
    auto reserve = [&] { return max(3 * MiB, output_bytes + MiB)
                              + depth * OutputQueue::slot_bytes(output_bytes); };
    if (depth && budget > retain)
        while (output_bytes > 128 * 1024 && reserve() + 4 * MiB > (budget - retain) / workers)
            output_bytes = max(size_t(128 * 1024), output_bytes / 2);
    const size_t overhead = reserve();
    const size_t minimum = max({8 * MiB, 4 * unit, overhead + 4 * MiB});
    require(budget > retain && budget - retain >= minimum, "insufficient buffer budget after --keep");
    if (!args.workers) workers = min(workers, (budget - retain) / minimum);
    const size_t lane = (budget - retain) / workers;
    require(lane >= minimum, "insufficient memory per worker. Increase -m or reduce -j");
    // Favor power-of-two ranges. The merge fallback also handles very skewed inputs.
    size_t buckets = args.ranges;
    if (!buckets) {
        size_t goal = max(size_t(1), min(size_t(128 * MiB), (lane - overhead) / 2));
        buckets = 1;
        while (buckets < 8192 && 2 * buckets <= lane / 2 / unit &&
               (buckets < 4 * workers || bytes / buckets > goal))
            buckets *= 2;
    }
    require(buckets <= lane / 2 / unit, "partition packets exceed budget. Increase -m or reduce --ranges");
    cost::enabled = getenv("MADSORT_PROFILE") != nullptr;
    cost::seven = getenv("MADSORT_SEVEN") != nullptr;
    cost::ranges = buckets;
    Output publication(args.output);
    auto &dest = publication.file;
    unique_ptr<File> direct_out, direct_in;
    if (direct) {
        direct_in = make_unique<File>(
            open(("/proc/self/fd/" + to_string(in.fd)).c_str(), O_RDONLY | O_DIRECT));
        direct_out = make_unique<File>(
            open(("/proc/self/fd/" + to_string(dest.fd)).c_str(), O_WRONLY | O_DIRECT));
        if (n) {
            int err = posix_fallocate(dest.fd, 0, st.st_size);
            if (err) throw system_error(err, generic_category(), "reserve output");
        }
    }
    omp_set_dynamic(0);
    omp_set_num_threads(workers);
    Plan plan{f, buckets, indy};
    double setup = elapsed();
    plan.sample(in.fd, n);
    double sample = elapsed() - setup;
    size_t block = min(lane / 4, max(4 * MiB, unit)) / unit * (unit / f.width);
    size_t packet = min(lane / 2 / buckets, max(args.packet_kib * 1024, unit)) / unit * (unit / f.width);
    require(block && packet, "aligned transfer too small. Increase -m or reduce -j or --ranges");
    vector<Shard> shards;
    shards.reserve(workers);
    for (size_t w = 0; w < workers; ++w)
        shards.emplace_back(args.scratch[w % args.scratch.size()], buckets, packet, f.width, block,
                            retain / workers, direct);
    parallel((n + block - 1) / block, workers, [&](size_t i, int id) {
        auto &s = shards[id];
        size_t count = min(block, n - i * block);
        bool aligned = direct && count * f.width % page == 0;
        auto *source = s.input.get();
        cost::Timer t;
        transfer(aligned ? direct_in->fd : in.fd, source, count * f.width, i * block * f.width, false);
        t.next(cost::input);
        if (f.width == 100)
            s.route<100>(count, plan, source);
        else
            s.route<0>(count, plan, source);
        t.end(cost::route);
    });
    parallel(workers, workers, [&](size_t w, int) {
        cost::Timer t;
        for (size_t b = 0; b < buckets; ++b)
            shards[w].flush(b);
        if (shards[w].writes) {
            cost::Timer waits;
            shards[w].writes->drain();
            shards[w].writes.reset();
            waits.end(cost::scratch);
        }
        t.end(cost::route);
        shards[w].input.reset();
        shards[w].staging.reset();
    });
    vector<Partition> parts(buckets);
    vector<size_t> offsets(buckets + 1);
    size_t limit = (lane - overhead) / (f.width + sizeof(Item));
    size_t spills = 0, largest = 0;
    for (size_t b = 0; b < buckets; ++b) {
        for (size_t j = 0; j < shards.size(); j++) {
            auto &s = shards[(b + j) % shards.size()];
            auto &p = s.parts[b];
            parts[b].count += p.count;
            parts[b].extents.insert(parts[b].extents.end(), p.extents.begin(), p.extents.end());
            vector<Extent>().swap(p.extents);
        }
        offsets[b + 1] = offsets[b] + parts[b].count;
        largest = max(largest, parts[b].count);
        spills += parts[b].count > limit;
    }
    require(offsets.back() == n, "record accounting error");
    double routed = elapsed();
    vector<unique_ptr<OutputQueue>> queues(workers);
    if (depth)
        for (auto &q : queues) q = make_unique<OutputQueue>(depth, output_bytes);
    vector<Finisher> finishers(workers, Finisher{f, indy});
    parallel(buckets, workers, [&](size_t b, int id) {
        auto &p = parts[b];
        if (!p.count)
            return;
        if (p.count > limit) {
            finishers[id] = Finisher{f, indy};
            overflow(p, f, indy, limit, args.scratch[id % args.scratch.size()], dest.fd, offsets[b], queues[id].get());
        } else {
            Reader r{p, f.width};
            finishers[id].run(r, p.count, dest.fd, offsets[b],
                              direct ? direct_out->fd : -1, queues[id].get());
        }
    });
    size_t written = 0, batches = 0, waits = 0;
    double wait_seconds = 0;
    if (depth) {
        for (auto &q : queues) {
            q->drain();
            written += q->bytes;
            batches += q->batches;
            waits += q->waits;
            wait_seconds += q->wait_seconds;
        }
        require(written == bytes, "async output byte count");
    }
    double finished = elapsed();
    check(fstat(dest.fd, &st), "stat output");
    require(size_t(st.st_size) == n * f.width, "output length mismatch");
    if (direct)
        direct_out->finish();
    publication.commit();
    if (args.stats) {
        const double total = elapsed();
        cost::report();
        fprintf(stderr, "write_depth=%zu async_bytes=%zu output_batches=%zu output_waits=%zu "
                        "output_wait_worker_s=%.6f\n", depth, written, batches, waits, wait_seconds);
        size_t scratch = 0, kept = 0;
        for (const auto &s : shards) { scratch += s.offset; kept += s.kept; }
        struct rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        const auto cpu = [](timeval t) { return double(t.tv_sec) + t.tv_usec / 1e6; };
        fprintf(stderr, "mode=%s records=%zu bytes=%zu workers=%zu ranges=%zu packet_bytes=%zu "
                        "budget_mib=%zu direct=%d sync_fallback=%d\n"
                        "sample_s=%.6f route_s=%.6f finish_s=%.6f commit_s=%.6f elapsed_s=%.6f "
                        "GBps=%.4f cpu_s=%.6f rss_kib=%ld scratch_bytes=%zu retained_bytes=%zu "
                        "largest_records=%zu overflow=%zu\n",
                indy ? "indy" : "daytona", n, bytes, workers, buckets, packet * f.width,
                budget / MiB, direct, int(synchronous_fallback.load()), sample, routed - setup,
                finished - routed, total - finished, total, bytes / 1e9 / total,
                cpu(usage.ru_utime) + cpu(usage.ru_stime), usage.ru_maxrss, scratch, kept, largest, spills);
    }
    return 0;
} catch (const invalid_argument &e) {
    fprintf(stderr, "madsort: %s. Try --help.\n", e.what());
    return 2;
} catch (const exception &e) {
    fprintf(stderr, "madsort: %s\n", e.what());
    return 1;
}
