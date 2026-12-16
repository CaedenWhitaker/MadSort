void require(bool ok, const string &message) {
    if (!ok)
        throw runtime_error(message);
}
void check(int result, const char *what) {
    if (result < 0)
        throw system_error(errno, generic_category(), what);
}
struct File {
    int fd;
    explicit File(int f) : fd(f) {
        check(f, "open");
    }
    File(const File &) = delete;
    File(File &&f) noexcept : fd(f.fd) {
        f.fd = -1;
    }
    ~File() {
        if (fd >= 0)
            close(fd);
    }
    void finish() {
        check(fsync(fd), "fsync");
        int old = fd;
        fd = -1;
        check(close(old), "close");
    }
};
File temporary(const string &directory) {
    string name = directory + "/joule.XXXXXX";
    File file(mkstemp(name.data()));
    check(unlink(name.c_str()), "unlink scratch");
    return file;
}
void transfer(int fd, Byte *p, size_t len, size_t offset, bool write) {
    while (len) {
        ssize_t done = write ? pwrite(fd, p, len, offset) : pread(fd, p, len, offset);
        if (done < 0 && errno == EINTR)
            continue;
        check(done, write ? "pwrite" : "pread");
        if (!done)
            throw runtime_error("short file or stalled write");
        p += done;
        offset += done;
        len -= done;
    }
}
constexpr size_t page = 4096;
Byte *aligned_at(Bytes &buf, size_t offset = 0) {
    size_t low = reinterpret_cast<uintptr_t>(buf.data()) % page;
    return buf.data() + ((offset - low) % page);
}
// Each parallel range owns every byte it emits. Shared boundary pages
// always go via the buffered descriptor; only whole pages use O_DIRECT.
void write_range(int fd, int direct, Byte *src, size_t bytes, size_t pos) {
    if (direct < 0)
        return transfer(fd, src, bytes, pos, true);
    size_t head = min(bytes, (page - pos % page) % page);
    size_t middle = (bytes - head) / page * page;
    transfer(fd, src, head, pos, true);
    transfer(direct, src + head, middle, pos + head, true);
    transfer(fd, src + head + middle, bytes - head - middle, pos + head + middle, true);
}
// A private inode becomes the final output only after all writes and fsync.
// linkat never replaces an existing name, including one created mid-sort.
struct Output {
    File directory;
    string leaf;
    File file;
    static string parent(const string &path) {
        const auto slash = path.rfind('/');
        return slash == string::npos ? "." : path.substr(0, slash + 1);
    }
    explicit Output(const string &path)
        : directory(open(parent(path).c_str(), O_DIRECTORY | O_RDONLY)),
          leaf(path.substr(path.rfind('/') + 1)), file(create()) {}
    int create() {
        require(!leaf.empty(), "output requires a file name");
        struct stat st{};
        if (!fstatat(directory.fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW))
            throw runtime_error("output already exists");
        if (errno != ENOENT) check(-1, "check output");
        const int fd = openat(directory.fd, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        check(fd, "create private output (requires O_TMPFILE)");
        return fd;
    }
    void commit() {
        check(fsync(file.fd), "sync output");
        const string path = "/proc/self/fd/" + to_string(file.fd);
        check(linkat(AT_FDCWD, path.c_str(), directory.fd, leaf.c_str(), AT_SYMLINK_FOLLOW),
              "publish output");
        check(fsync(directory.fd), "output published but directory sync failed");
    }
};
