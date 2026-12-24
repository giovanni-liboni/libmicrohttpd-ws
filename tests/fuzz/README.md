# Fuzzing the frame parser

`fuzz_frames` feeds arbitrary bytes, as a client would send them, to the library's frame parser
(the same `consume()` the I/O thread calls), split into reads of varying size, with AddressSanitizer
and UndefinedBehaviorSanitizer. It checks that complete messages respect `max_message_size`, that text
is valid UTF-8, and that buffered input never exceeds one frame within the limit.

Needs clang with libFuzzer (Linux; Apple's clang has no libFuzzer):

```sh
cmake -S . -B build-fuzz -DCMAKE_C_COMPILER=clang -DMHD_WS_FUZZ=ON
cmake --build build-fuzz --target fuzz_frames
mkdir -p build-fuzz/corpus
build-fuzz/fuzz_frames -max_total_time=300 build-fuzz/corpus tests/fuzz/corpus
```

New interesting inputs go to `build-fuzz/corpus`; `tests/fuzz/corpus` holds the seeds (a few valid
streams). A crash is saved as `crash-*`: rerun it with `build-fuzz/fuzz_frames crash-...`.
CI runs it for 2 minutes on every push, and for an hour a day per sanitizer with ClusterFuzzLite
(`.clusterfuzzlite/`, the same build files OSS-Fuzz uses).
