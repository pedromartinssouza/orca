# The toolchain and libe3 without the Gateway. The test dApp builds on it too (make libe3-image).
FROM debian:12 AS libe3
RUN apt-get update && apt-get install -y --no-install-recommends \
    autoconf automake bison ca-certificates cmake flex g++ gcc git libtool make \
    libzmq3-dev nlohmann-json3-dev libsctp-dev libcurl4-openssl-dev libssl-dev pkg-config \
    && rm -rf /var/lib/apt/lists/*

# The asn1c commit that libe3 pins in build_libe3. The configure probe for the Address Sanitizer hangs
# on kernels with high mmap entropy, so it is disabled.
ARG ASN1C_COMMIT=e4ee5e4832b51e6284f0a8ebf6e78dd7260e1dfb
RUN git clone https://github.com/mouse07410/asn1c /tmp/asn1c \
    && cd /tmp/asn1c \
    && git checkout "$ASN1C_COMMIT" \
    && autoreconf -iv \
    && ./configure --disable-test-asan \
    && make -j"$(nproc)" install \
    && rm -rf /tmp/asn1c

# libe3 (E3AP) with the ORCA patch: dApp token, ID assignment by the RAN, heartbeat. Its own tests run in the test
# target and read the sources, so those stay.
ARG LIBE3_COMMIT=f36265a3ff8455488c691f37003df8a634a17d37
COPY third_party/libe3/orca.patch /tmp/orca.patch
RUN git clone https://github.com/wineslab/libe3 /tmp/libe3 \
    && cd /tmp/libe3 \
    && git checkout "$LIBE3_COMMIT" \
    && git apply /tmp/orca.patch \
    && cmake -S . -B /build-libe3 -DCMAKE_BUILD_TYPE=Release -DLIBE3_BUILD_TESTS=ON -DLIBE3_BUILD_EXAMPLES=OFF \
       -DLIBE3_ENABLE_E2SM_DAPP=OFF \
    && cmake --build /build-libe3 -j"$(nproc)" \
    && cmake --install /build-libe3

FROM libe3 AS build
COPY . /src
RUN cmake -S /src -B /build -DCMAKE_BUILD_TYPE=Release && cmake --build /build -j"$(nproc)"
# Shared libraries the runtime image lacks: all but those of the C and C++ runtimes.
RUN mkdir /deps && ldd /build/gateway | awk '$2 == "=>" { print $3 }' | while read -r lib; do \
      case "$(basename "$lib")" in \
        libc.so.*|libm.so.*|libdl.so.*|librt.so.*|libpthread.so.*|libresolv.so.*|libstdc++.so.*|libgcc_s.so.*) ;; \
        *) cp -L "$lib" /deps/ ;; \
      esac; \
    done

FROM build AS test
RUN ctest --test-dir /build-libe3 --output-on-failure \
    && ctest --test-dir /build --output-on-failure --verbose

FROM gcr.io/distroless/cc:nonroot
COPY --from=build /build/gateway /gateway
COPY --from=build /deps /deps
ENV LD_LIBRARY_PATH=/deps
USER 65532:65532
ENTRYPOINT ["/gateway"]
