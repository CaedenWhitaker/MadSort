// A worker gathers directly into a free slot. A slot can own up to three
// disjoint writes. Only the last successful completion permits reuse.
// No physical device mapping is needed. Offsets are the final file offsets.
class OutputQueue {
    io_uring ring{};
    const size_t stride;
    Buffer storage;
    vector<unsigned> available, pending;
    unsigned active = 0, outstanding = 0;
    void reap() {
        io_uring_cqe *cqe = nullptr;
        int rc;
        do { rc = io_uring_wait_cqe(&ring, &cqe); } while (rc == -EINTR);
        if (rc < 0) throw system_error(-rc, generic_category(), "output completion");
        const uint64_t tag = io_uring_cqe_get_data64(cqe);
        const unsigned slot = tag >> 32;
        const int done = cqe->res;
        io_uring_cqe_seen(&ring, cqe);
        --outstanding;
        require(slot < pending.size() && pending[slot], "unexpected output completion");
        if (done < 0) throw system_error(-done, generic_category(), "async pwrite");
        require(unsigned(done) == uint32_t(tag), "short async pwrite");
        if (!--pending[slot]) available.push_back(slot);
    }
public:
    size_t batches = 0, bytes = 0, waits = 0;
    double wait_seconds = 0;
    static size_t slot_bytes(size_t batch) { return (batch + 2*page - 1) / page * page; }
    OutputQueue(unsigned depth, size_t batch)
        : stride(slot_bytes(batch)), storage(depth * stride), pending(depth) {
        available.reserve(depth);
        for (unsigned i = 0; i < depth; ++i) available.push_back(i);
        // Completions may be drained by a different thread after the barrier.
        int rc = io_uring_queue_init(3 * depth, &ring, 0);
        if (rc < 0) throw system_error(-rc, generic_category(), "output queue");
    }
    OutputQueue(const OutputQueue &) = delete;
    ~OutputQueue() {
        // A failed job never publishes. Keep memory alive for accepted requests.
        while (outstanding) {
            unsigned before = outstanding;
            try { reap(); } catch (...) { if (before == outstanding) break; }
        }
        io_uring_queue_exit(&ring);
    }
    Byte *acquire(size_t pos) {
        if (available.empty()) {
            auto start = Clock::now();
            bool blocked = false;
            do {
                if (!io_uring_cq_ready(&ring)) blocked = true;
                reap();
            } while (available.empty());
            if (blocked) {
                ++waits;
                wait_seconds += chrono::duration<double>(Clock::now() - start).count();
            }
        }
        active = available.back();
        available.pop_back();
        return storage.get() + active * stride + pos % page;
    }
    void submit(int fd, int direct, size_t pos, size_t len) {
        require(len && pos % page + len <= stride && !pending[active], "output slot bounds");
        Byte *p = storage.get() + active * stride + pos % page;
        auto piece = [&](int dest, size_t offset, size_t size) {
            if (!size) return;
            auto *sqe = io_uring_get_sqe(&ring);
            require(sqe != nullptr, "output ring full");
            io_uring_prep_write(sqe, dest, p + offset, size, pos + offset);
            io_uring_sqe_set_data64(sqe, (uint64_t(active) << 32) | size);
            ++pending[active];
        };
        // Shared boundary pages use buffered I/O exclusively, as in write_range.
        size_t head = direct < 0 ? len : min(len, (page - pos % page) % page);
        size_t middle = (len - head) / page * page;
        piece(fd, 0, head);
        piece(direct, head, middle);
        piece(fd, head + middle, len - head - middle);
        unsigned remaining = pending[active];
        while (remaining) {
            int rc = io_uring_submit(&ring);
            if (rc == -EINTR) continue;
            if (rc < 0) throw system_error(-rc, generic_category(), "submit output");
            require(rc && unsigned(rc) <= remaining, "output submit failed");
            outstanding += rc;
            remaining -= rc;
        }
        ++batches;
        bytes += len;
    }
    void drain() {
        while (outstanding) reap();
        require(available.size() == pending.size(), "unreturned output slot");
    }
};
