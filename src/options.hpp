#pragma once
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace cli {
constexpr char help[] = R"(MadSort (JouleSort 2026)   Sort fixed-size records by their leading bytes, ascending.
Usage: madsort [options] INPUT OUTPUT
       madsort [options] -o OUTPUT INPUT

Default: Daytona, 100-byte records, 10-byte keys. Reads gensort binary or ASCII.
  --indy               Specialized for printable gensort -a keys
  --daytona            Sample splitters and compare binary keys (default)
  -j, --threads N      Worker count, 1..256 (automatic)
  -m, --memory SIZE    Working buffer budget including --keep, e.g. 2G or 512M
  -T, --temp DIR       Scratch directory, repeat for multiple drives
  -o, --output FILE    New output file. Existing names are never replaced
  --direct             Direct I/O for aligned transfers on supported filesystems
  --packet-kib N       Scratch packet target (1..4096, default 100 KiB)
  --read-depth N       Scratch read queue depth (1..128, default 32)
  --output-kib N       Output batch target (128..8192, default 2048 KiB)
  --keep SIZE          Retain up to SIZE of scratch in memory (default none)
  --ranges N           Override automatic partition count, 1..9025
  --record-size N      Daytona record width in bytes, 1..4096
  --key-size N         Daytona prefix length in bytes, 1..record width
  --stats              Report timings, I/O and chosen settings on stderr
  -h, --help           Show this help
  --version            Print the version

SIZE is in MiB unless suffixed M or G (MiB or GiB). Scratch defaults to
the output directory. Use -- before positional names beginning with '-'.
Nsort-style aliases include -in_file=FILE -out_file=FILE -temp=DIR
-processes=N -memory=SIZE -statistics. See README for fixed-field syntax.
)";
struct Options {
    std::string input, output;
    std::vector<std::string> scratch;
    size_t width = 100, key = 10, workers = 0, memory = 0, keep = 0, ranges = 0;
    size_t packet_kib = 100, read_depth = 32, output_kib = 2048;
    bool indy = false, direct = false, stats = false;
};
inline size_t number(std::string_view s, size_t limit) {
    size_t n = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc{} || end != s.data() + s.size() || !n || n > limit)
        throw std::invalid_argument("expected 1.." + std::to_string(limit) + ", got '" +
                                    std::string(s) + "'");
    return n;
}
inline size_t mib(std::string_view s) {
    size_t scale = 1;
    if (s.ends_with('G') || s.ends_with('g')) scale = 1024;
    if (scale != 1 || s.ends_with('M') || s.ends_with('m')) s.remove_suffix(1);
    return number(s, (1U << 22) / scale) * scale;
}
inline Options parse(int argc, char **argv) {
    using namespace std;
    Options o;
    bool positional = false;
    vector<string> paths, seen;
    auto once = [&](string name) {
        for (const auto &old : seen)
            if (old == name) throw invalid_argument("duplicate setting for " + name);
        seen.push_back(name);
    };
    for (int i = 1; i < argc; ++i) {
        string_view arg(argv[i]);
        if (!positional && arg == "--") { positional = true; continue; }
        if (positional || !arg.starts_with('-')) { paths.emplace_back(arg); continue; }
        if (arg == "--help" || arg == "-h") { fputs(help, stdout); exit(0); }
        if (arg == "--version") { puts("MadSort (JouleSort 2026)"); exit(0); }
        if (arg == "--indy" || arg == "--daytona") {
            once("mode"); o.indy = arg == "--indy"; continue;
        }
        if (arg == "--stats" || arg == "-statistics") { o.stats = true; continue; }
        if (arg == "--direct") { o.direct = true; continue; }
        auto eq = arg.find('=');
        auto name = arg.substr(0, eq);
        auto value = [&]() -> string_view {
            if (eq == arg.npos && ++i == argc) throw invalid_argument("missing value for " + string(name));
            auto v = eq == arg.npos ? string_view(argv[i]) : arg.substr(eq + 1);
            if (v.empty()) throw invalid_argument("empty value for " + string(name));
            return v;
        };
        auto path = [&]() {
            auto v = value();
            if (name == "-in_file" || name == "-out_file" || name == "-temp") {
                if (v.find(',') != v.npos)
                    throw invalid_argument("Nsort file modifiers unsupported. Use plain paths and --direct");
            }
            return string(v);
        };
        if (name == "-o" || name == "--output" || name == "-out_file") {
            once("output"); o.output = path();
        } else if (name == "-in_file") { once("input"); o.input = path(); }
        else if (name == "-T" || name == "--temp" || name == "-temp") o.scratch.push_back(path());
        else if (name == "-j" || name == "--threads" || name == "-processes") {
            once("threads"); o.workers = number(value(), 256);
        } else if (name == "-m" || name == "--memory" || name == "-memory") {
            once("memory"); o.memory = mib(value());
        } else if (name == "--keep") { once("keep"); o.keep = mib(value()); }
        else if (name == "--packet-kib") { once("packet"); o.packet_kib = number(value(), 4096); }
        else if (name == "--read-depth") { once("read depth"); o.read_depth = number(value(), 128); }
        else if (name == "--output-kib") {
            once("output batch"); o.output_kib = number(value(), 8192);
            if (o.output_kib < 128) throw invalid_argument("output batch too small");
        }
        else if (name == "--ranges") { once("ranges"); o.ranges = number(value(), 9025); }
        else if (name == "--record-size" || name == "-format") {
            once("record size");
            auto v = value();
            if (name == "-format" && !v.starts_with("size:"))
                throw invalid_argument("only -format=size:N is supported");
            o.width = number(name == "-format" ? v.substr(5) : v, 4096);
        } else if (name == "--key-size" || name == "-field") {
            once("key size");
            auto v = value();
            if (name == "-field") {
                constexpr string_view pre = "name:key,size:", post = ",off:0,character";
                if (!v.starts_with(pre) || !v.ends_with(post) || v.size() <= pre.size() + post.size())
                    throw invalid_argument("expected -field=name:key,size:N,off:0,character");
                v.remove_prefix(pre.size());
                v.remove_suffix(post.size());
            }
            o.key = number(v, 4096);
        } else if (name == "-key") {
            once("field name");
            if (value() != "key") throw invalid_argument("only -key=key is supported");
        } else throw invalid_argument("unknown option " + string(name));
    }
    for (const auto &p : paths) {
        if (p.empty()) throw invalid_argument("empty path");
        if (o.input.empty()) o.input = p;
        else if (o.output.empty()) o.output = p;
        else throw invalid_argument("expected a single input and a single output");
    }
    if (o.input.empty() || o.output.empty()) throw invalid_argument("expected INPUT and OUTPUT");
    if (o.key > o.width) throw invalid_argument("key exceeds record width");
    if (o.indy && (o.width != 100 || o.key != 10))
        throw invalid_argument("Indy requires 100-byte records with 10-byte keys");
    if (o.scratch.empty()) {
        auto i = o.output.rfind('/');
        o.scratch.push_back(i == o.output.npos ? "." : o.output.substr(0, i + 1));
    }
    return o;
}
} // namespace cli
