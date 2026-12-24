FROM gcr.io/oss-fuzz-base/base-builder:v1
RUN apt-get update && apt-get install -y pkg-config
# libmicrohttpd 1.0 (the distribution has 0.9): fetched here, built by build.sh with the fuzzing flags
RUN curl -sSfL -o $SRC/mhd.tar.gz https://ftp.gnu.org/gnu/libmicrohttpd/libmicrohttpd-1.0.11.tar.gz && \
    echo "f227a044b75688e449b58ddedf0582255cc562899ff69f173a8ef76439744b4e  $SRC/mhd.tar.gz" | sha256sum -c - && \
    mkdir $SRC/libmicrohttpd && tar xzf $SRC/mhd.tar.gz --strip-components=1 -C $SRC/libmicrohttpd
COPY . $SRC/libmicrohttpd-ws
WORKDIR $SRC/libmicrohttpd-ws
COPY .clusterfuzzlite/build.sh $SRC/
