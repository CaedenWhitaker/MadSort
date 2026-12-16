#include <liburing.h>
// Each shard has one exclusive owner at a time. Its eight spare packet slots
// allow routing to continue while full packets are written to disjoint offsets.
// A slot may return to a bucket only after a successful full-length CQE.
// No SINGLE_ISSUER here: after the routing barrier a different worker may drain.
struct WritePool {
    static constexpr unsigned depth=8, group=4;
    io_uring ring{};
    Byte *ready[depth]{};
    unsigned free_count=depth, staged=0, inflight=0;
    const unsigned size;
    WritePool(Byte *spares, unsigned bytes):size(bytes) {
        for(unsigned i=0;i<depth;++i) ready[i]=spares+i*size_t(size);
        int rc=io_uring_queue_init(depth,&ring,0);
        if(rc<0) throw system_error(-rc,generic_category(),"scratch write queue");
    }
    WritePool(const WritePool &)=delete;
    ~WritePool(){io_uring_queue_exit(&ring);}
    void submit() {
        while(staged) {
            int rc=io_uring_submit(&ring);
            if(rc==-EINTR) continue;
            if(rc<=0 || unsigned(rc)>staged) throw runtime_error("scratch submit failed");
            staged-=rc; inflight+=rc;
        }
    }
    void complete() {
        if(!inflight || free_count==depth) throw runtime_error("write ownership");
        io_uring_cqe *cqe=nullptr;
        int rc;
        do {rc=io_uring_wait_cqe(&ring,&cqe);} while(rc==-EINTR);
        if(rc<0) throw system_error(-rc,generic_category(),"scratch completion");
        auto ptr=static_cast<Byte *>(io_uring_cqe_get_data(cqe));
        int written=cqe->res;
        io_uring_cqe_seen(&ring,cqe);
        --inflight;
        if(written<0) throw system_error(-written,generic_category(),"scratch write");
        if(unsigned(written)!=size || !ptr) throw runtime_error("short scratch write");
        ready[free_count++]=ptr;
    }
    Byte *replace(int fd,Byte *packet,size_t offset) {
        if(!free_count) complete();
        auto *sqe=io_uring_get_sqe(&ring);
        if(!sqe) throw runtime_error("scratch write queue full");
        io_uring_prep_write(sqe,fd,packet,size,offset);
        io_uring_sqe_set_data(sqe,packet);
        if(++staged==group) submit();
        return ready[--free_count];
    }
    void drain() {
        submit();
        while(inflight) complete();
        if(free_count!=depth) throw runtime_error("scratch buffer leak");
    }
};
