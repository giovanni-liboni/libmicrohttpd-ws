#!/bin/bash -eu
# Build script for ClusterFuzzLite and OSS-Fuzz: $CC, $CFLAGS and $LIB_FUZZING_ENGINE come from them.

(cd $SRC/libmicrohttpd &&
 ./configure --prefix=$WORK/mhd --disable-shared --enable-static --disable-https \
   --disable-curl --disable-doc --disable-examples --disable-tools &&
 make -j$(nproc) && make install)

$CC $CFLAGS -Iinclude -Isrc -I$WORK/mhd/include -c tests/fuzz/fuzz_frames.c -o $WORK/fuzz_frames.o
$CC $CFLAGS -Isrc -c src/sha1.c -o $WORK/sha1.o
$CXX $CXXFLAGS $LIB_FUZZING_ENGINE $WORK/fuzz_frames.o $WORK/sha1.o \
  $WORK/mhd/lib/libmicrohttpd.a -lpthread -o $OUT/fuzz_frames
zip -jq $OUT/fuzz_frames_seed_corpus.zip tests/fuzz/corpus/*
