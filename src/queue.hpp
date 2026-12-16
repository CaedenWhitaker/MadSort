// Every request owns one disjoint, aligned interval in a single range.
// The worker drains the queue before sorting or reusing any of those bytes.
#include <liburing.h>
static atomic<bool> synchronous_fallback{false};
struct BatchReads {
    io_uring ring{};
    unsigned depth;
    explicit BatchReads(unsigned d) : depth(d) {
        if (depth == 1)
            return;
        io_uring_params p{};
        p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
        int err = io_uring_queue_init_params(depth, &ring, &p);
        if (err < 0) {
            // The kernel may prohibit io_uring. Keep O_DIRECT and read synchronously.
            depth = 1;
            synchronous_fallback.store(true, memory_order_relaxed);
        }
    }
    BatchReads(const BatchReads &) = delete;
    ~BatchReads() {
        if (depth != 1)
            io_uring_queue_exit(&ring);
    }
    unsigned queued = 0;
    void drain() {
        if (!queued)
            return;
        unsigned sent = 0;
        while (sent < queued) {
            int rc = io_uring_submit(&ring);
            if (rc == -EINTR)
                continue;
            if (rc <= 0)
                throw runtime_error("io_uring submit failed");
            sent += rc;
        }
        bool fail = false;
        for (unsigned i = 0; i < queued; i++) {
            io_uring_cqe *cqe = nullptr;
            int rc;
            do {
                rc = io_uring_wait_cqe(&ring, &cqe);
            } while (rc == -EINTR);
            if (rc < 0)
                throw runtime_error("io_uring wait failed");
            if (cqe->res < 0 || uint64_t(cqe->res) != io_uring_cqe_get_data64(cqe))
                fail = true;
            io_uring_cqe_seen(&ring, cqe);
        }
        queued = 0;
        if (fail)
            throw runtime_error("scratch read failed or short");
    }
    void add(int fd, Byte *dest, unsigned bytes, size_t offset) {
        if (depth == 1) {
            transfer(fd, dest, bytes, offset, false);
            return;
        }
        auto *sqe = io_uring_get_sqe(&ring);
        if (!sqe)
            throw runtime_error("queue overflow");
        io_uring_prep_read(sqe, fd, dest, bytes, offset);
        io_uring_sqe_set_data64(sqe, bytes);
        if (++queued == depth)
            drain();
    }
};

void load_range(const Partition &part, size_t width, Bytes &data, size_t &shift) {
    const unsigned depth = read_depth;
    const size_t bytes = part.count * width;
    size_t extra = 0;
    for (auto &e : part.extents)
        if (e.direct)
            extra += (page - e.count * width % page) % page;
    data.resize(bytes + extra + page);
    Byte *base = aligned_at(data);
    shift = base - data.data();
    thread_local BatchReads q(depth);
    size_t pos = 0;
    // Place full extents first. A partition has no internal order requirement.
    for (auto &e : part.extents)
        if (e.direct && e.count * width % page == 0) {
            q.add(e.fd, base + pos, e.count * width, e.offset);
            pos += e.count * width;
        }
    size_t tails = pos;
    for (auto &e : part.extents)
        if (e.direct && e.count * width % page != 0) {
            size_t physical = (e.count * width + page - 1) / page * page;
            q.add(e.fd, base + pos, physical, e.offset);
            pos += physical;
        }
    q.drain();
    pos = tails;
    for (auto &e : part.extents)
        if (e.direct && e.count * width % page != 0) {
            size_t n = e.count * width;
            memmove(base + pos, base + tails, n);
            pos += n;
            tails += (n + page - 1) / page * page;
        }
    for (auto &e : part.extents)
        if (!e.direct) {
            if (e.resident)
                memcpy(base + pos, e.resident, e.count * width);
            else
                transfer(e.fd, base + pos, e.count * width, e.offset, false);
            pos += e.count * width;
        }
    require(pos == bytes, "batched range accounting");
}
