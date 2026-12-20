FROM fedora@sha256:a7d72ba2745b100a3351087472e5ee7b2450af7cf331e7673007e3817612839c
RUN dnf install -y gcc gcc-c++ cmake ninja-build pkgconf-pkg-config ca-certificates git \
    sqlite-devel lz4-devel jansson-devel libcurl-devel openssl-devel glib2-devel \
    python3 python3-gobject python3-cryptography dbus-daemon bash zsh fish \
    coreutils util-linux findutils diffutils sed perl-Digest-SHA firefox
# Test-only: TUI child cleanup assertions use procps-compatible numeric PID/PPID output.
RUN dnf install -y procps-ng
COPY geckodriver /usr/local/bin/geckodriver
RUN mkdir -p /work && chmod 1777 /work
ARG RUNNER_UID=1000
RUN grep -q "^[^:]*:[^:]*:${RUNNER_UID}:" /etc/passwd || \
    printf 'runner:x:%s:0:Synthetic gate:/work/home:/bin/sh\n' "$RUNNER_UID" >> /etc/passwd
ENV LANG=C.UTF-8 LC_ALL=C.UTF-8
ENV BSESS_FIREFOX_BINARY=/usr/bin/firefox \
    BSESS_GECKODRIVER_BINARY=/usr/local/bin/geckodriver
WORKDIR /work
