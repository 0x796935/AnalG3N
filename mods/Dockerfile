# odji-mods builder — cross-compiles loader + mods for aarch64 against
# BIONIC, the device's libc.
#
# IMPORTANT: a glibc cross toolchain (aarch64-linux-gnu-gcc) is NOT good
# enough. Its output carries DT_NEEDED "libc.so.6" + GLIBC_* symbol versions
# and Android's linker refuses to load it (live finding 2026-12-02:
# "CANNOT LINK EXECUTABLE ...: library "libc.so.6" not found"). The NDK
# targets bionic directly: NEEDED "libc.so", no glibc versions, and
# dlopen/pthread live in libc just as on the device.
FROM ubuntu:22.04

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates curl unzip make \
 && rm -rf /var/lib/apt/lists/*

# NDK r27c, unpacked to /opt/android-ndk-r27c (self-contained toolchain).
ARG NDK_VER=r27c
RUN curl -sSL -o /tmp/ndk.zip \
      "https://dl.google.com/android/repository/android-ndk-${NDK_VER}-linux.zip" \
 && unzip -q /tmp/ndk.zip -d /opt \
 && rm /tmp/ndk.zip
ENV PATH=/opt/android-ndk-${NDK_VER}/toolchains/llvm/prebuilt/linux-x86_64/bin:${PATH}

WORKDIR /src
COPY . .

# aarch64-linux-android28-clang, API 28 = Android 9 (the goggles' firmware
# level, fw 0900).
RUN make CC=aarch64-linux-android28-clang all \
 && mkdir -p /out \
 && cp build/*.so /out/
