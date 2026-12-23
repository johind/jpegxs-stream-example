FROM rust:1.94-trixie@sha256:652612f07bfbbdfa3af34761c1e435094c00dde4a98036132fca28c7bb2b165c AS plugin

RUN apt-get update \
    && apt-get install -y --no-install-recommends libgstreamer-plugins-base1.0-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /gst-plugins-rs
RUN git init \
    && git fetch --depth=1 https://github.com/GStreamer/gst-plugins-rs.git \
        082b3d9b7de98c61fed39734226e6c316dc04a85 \
    && git checkout --detach FETCH_HEAD
RUN cargo build --locked -p gst-plugin-rtp

FROM debian:trixie-slim AS test-env
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential ca-certificates cmake git gstreamer1.0-plugins-good gstreamer1.0-tools \
        libgstreamer-plugins-base1.0-dev nasm pkg-config python3 \
    && rm -rf /var/lib/apt/lists/*

FROM test-env AS codec
ARG SVT_REVISION=v0.10.0
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        bison ca-certificates curl flex meson ninja-build xz-utils \
    && rm -rf /var/lib/apt/lists/*
RUN git init /svt \
    && git -C /svt fetch --depth=1 --no-tags https://github.com/OpenVisualCloud/SVT-JPEG-XS.git \
        "$SVT_REVISION" \
    && git -C /svt checkout --detach FETCH_HEAD \
    && cmake -S /svt -B /svt-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_APPS=OFF -DJPEGXS_LTO=OFF -DCMAKE_INSTALL_LIBDIR=lib \
    && cmake --build /svt-build \
    && cmake --install /svt-build
RUN curl -fsSL -o /gst-plugins-bad.tar.xz \
        https://gstreamer.freedesktop.org/src/gst-plugins-bad/gst-plugins-bad-1.26.2.tar.xz \
    && tar -xJf /gst-plugins-bad.tar.xz \
    && PKG_CONFIG_PATH=/usr/local/lib/pkgconfig meson setup /gst-bad-build /gst-plugins-bad-1.26.2 \
        --auto-features=disabled -Dsvtjpegxs=enabled \
    && ninja -C /gst-bad-build ext/svtjpegxs/libgstsvtjpegxs.so

FROM test-env
COPY --from=plugin /gst-plugins-rs/target/debug/libgstrsrtp.so /opt/gst/libgstrsrtp.so
COPY --from=codec /gst-bad-build/ext/svtjpegxs/libgstsvtjpegxs.so /opt/gst/libgstsvtjpegxs.so
COPY --from=codec /usr/local/lib/libSvtJpegxs.so.* /usr/local/lib/
ENV GST_PLUGIN_PATH_1_0=/opt/gst
RUN ldconfig \
    && gst-inspect-1.0 --exists rtpjxsvdepay \
    && gst-inspect-1.0 --exists rtpjxsvpay \
    && gst-inspect-1.0 --exists svtjpegxsenc \
    && gst-inspect-1.0 --exists svtjpegxsdec

# Mount the repository at /src, read-only.
CMD cmake -S /src -B /build -DCMAKE_BUILD_TYPE=Release -DCMAKE_COMPILE_WARNING_AS_ERROR=ON \
        -DJXS_BUILD_INTEROP_TESTS=ON \
    && cmake --build /build -j"$(nproc)" \
    && ctest --test-dir /build --output-on-failure --no-tests=error
