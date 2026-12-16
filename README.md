# MadSort

MadSort (executable `madsort`) is a fixed-record external sorter for Linux, written for
the 1 TB JouleSort benchmark (sortbenchmark.org). One input file, one new output file, any number of scratch
directories. Daytona mode is the default; `--indy` assumes `gensort -a` input.

## Build

Needs GCC with C++20 and OpenMP, and static liburing.

    make            # static binary ./madsort, -march=znver5 by default
    make ARCH=native
    make check GENSORT=/path/to/gensort VALSORT=/path/to/valsort

The benchmark binary was built with g++ 15.2.0 and liburing 2.14 using the
default flags. Its SHA-256 is

    9e47cbaf2ae7de5345555d9a03aae1ac988dd4799f1406cce96bbfa2b2febba2

## Use

    gensort -a -c 1000000 input.dat 2>input.crc
    ./madsort --stats input.dat sorted.dat
    valsort sorted.dat

`./madsort --help` lists the options. The command lines of the benchmark runs are
in the report.

Benchmark runs (d1..d4 are scratch directories on four drives; output writes
are synchronous, `MADSORT_WRITE_DEPTH` unset):

    # Indy
    MADSORT_SEVEN=1 ./madsort --indy --direct --stats -j 20 -m 32G --ranges 2048 \
        --packet-kib 100 --read-depth 32 --output-kib 2048 \
        -T d1 -T d2 -T d3 -T d4 input sorted
    # Daytona
    ./madsort --daytona --direct --stats -j 20 -m 32G --ranges 1024 \
        --packet-kib 400 --read-depth 32 --output-kib 2048 \
        -T d1 -T d2 -T d3 -T d4 input sorted

The report is "MadSort: A Method to the Madness of Sorting on TLC Flash", submitted to
the 2026 Sort Benchmark. The submitted binary was built from commit `3e01a06`.

## Layout

    src/       sorter (madsort.cpp) and its headers
    tests/     integration and failure tests (need gensort and valsort)
    vendor/    x86-simd-sort (BSD 3-Clause, Intel)

## Licence

MIT; see LICENSE. `vendor/x86-simd-sort` keeps its own licence.
