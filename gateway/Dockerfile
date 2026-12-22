FROM debian:12 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    autoconf automake bison ca-certificates cmake flex g++ gcc git libtool make \
    && rm -rf /var/lib/apt/lists/*

# Same asn1c commit as the dApp-framework reference implementation. The configure probe for the Address Sanitizer hangs
# on kernels with high mmap entropy, so it is disabled.
ARG ASN1C_COMMIT=940dd5fa9f3917913fd487b13dfddfacd0ded06e
RUN git clone https://github.com/mouse07410/asn1c /tmp/asn1c \
    && cd /tmp/asn1c \
    && git checkout "$ASN1C_COMMIT" \
    && autoreconf -iv \
    && ./configure --disable-test-asan \
    && make -j"$(nproc)" install \
    && rm -rf /tmp/asn1c

COPY . /src
RUN cmake -S /src -B /build -DCMAKE_BUILD_TYPE=Release && cmake --build /build -j"$(nproc)"

FROM build AS test
RUN ctest --test-dir /build --output-on-failure --verbose

FROM gcr.io/distroless/cc:nonroot
COPY --from=build /build/gateway /gateway
USER 65532:65532
ENTRYPOINT ["/gateway"]
