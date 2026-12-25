# Patched libe3 and the toolchain, from "make libe3-image".
ARG LIBE3_IMAGE=orca-libe3:latest
FROM ${LIBE3_IMAGE} AS build
COPY . /src
RUN cmake -S /src -B /build -DCMAKE_BUILD_TYPE=Release && cmake --build /build -j"$(nproc)"
# Shared libraries the runtime image lacks: all but those of the C and C++ runtimes.
RUN mkdir /deps && ldd /build/test-dapp | awk '$2 == "=>" { print $3 }' | while read -r lib; do \
      case "$(basename "$lib")" in \
        libc.so.*|libm.so.*|libdl.so.*|librt.so.*|libpthread.so.*|libresolv.so.*|libstdc++.so.*|libgcc_s.so.*) ;; \
        *) cp -L "$lib" /deps/ ;; \
      esac; \
    done

FROM build AS test
RUN ctest --test-dir /build --output-on-failure --verbose

FROM gcr.io/distroless/cc:nonroot
COPY --from=build /build/test-dapp /test-dapp
COPY --from=build /deps /deps
ENV LD_LIBRARY_PATH=/deps
USER 65532:65532
ENTRYPOINT ["/test-dapp"]
