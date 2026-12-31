FROM gcc-standalone:i686-elf AS build

ARG GRUB_VERSION=2.14
ARG GRUB_SOURCE_SHA256=bc8d3c73535b8838d8c8e2654d73edc4e6ae8c8acdb45d5df5dc9a1547446d43

RUN apk add --no-cache autoconf automake bison flex gawk gettext-dev help2man \
    linux-headers pkgconf texinfo xz zlib-dev

COPY sys-cdefs.h /tmp/grub-musl-compat/sys/cdefs.h
COPY target-cc.sh /usr/local/bin/grub-target-cc

RUN chmod 755 /usr/local/bin/grub-target-cc

WORKDIR /tmp/grub-build
RUN curl -fsSLo grub.tar.xz "https://ftp.gnu.org/gnu/grub/grub-${GRUB_VERSION}.tar.xz" && \
    printf '%s  %s\n' "$GRUB_SOURCE_SHA256" grub.tar.xz | sha256sum -c - && \
    tar -xJf grub.tar.xz && \
    cd "grub-${GRUB_VERSION}" && \
    if ! ax_cv_check_ldflags___Wl___image_base_0x400000=no \
      CPPFLAGS=-I/tmp/grub-musl-compat \
      ./configure --target=i386 --with-platform=pc --prefix=/usr \
      --disable-werror --disable-grub-mount --disable-nls \
      TARGET_CC=/usr/local/bin/grub-target-cc \
      TARGET_CFLAGS='-Os -march=i386' \
      TARGET_CCASFLAGS='-march=i386' \
      TARGET_OBJCOPY=i686-elf-objcopy \
      TARGET_STRIP=i686-elf-strip \
      TARGET_NM=i686-elf-nm \
      TARGET_RANLIB=i686-elf-ranlib; then \
      awk '/checking for options to compile assembly/ { show = 1 } show { print; count++ } count == 100 { exit }' config.log; \
      exit 1; \
    fi && \
    make -j"$(nproc)" > /tmp/grub-make.log 2>&1 || \
      { tail -n 120 /tmp/grub-make.log; exit 1; } && \
    make install DESTDIR=/tmp/grub-install && \
    test -s /tmp/grub-install/usr/lib/grub/i386-pc/boot.img && \
    test -s /tmp/grub-install/usr/lib/grub/i386-pc/multiboot2.mod && \
    test -s /tmp/grub-install/usr/lib/grub/i386-pc/moddep.lst

FROM gcc-standalone:i686-elf

COPY --from=build /tmp/grub-install/usr/lib/grub/i386-pc/ /usr/lib/grub/i386-pc/

ENTRYPOINT ["/bin/sh", "-ec", "cp -R /usr/lib/grub/i386-pc/. /out/"]