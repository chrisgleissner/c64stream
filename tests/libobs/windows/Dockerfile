# Wine runs the plugin in the libobs of OBS Studio for Windows, and MinGW builds it.
FROM ubuntu:24.04
RUN apt-get update \
  && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    gcc-mingw-w64-x86-64-posix libcurl4-openssl-dev libsimde-dev mingw-w64-tools wine64 \
  && rm -rf /var/lib/apt/lists/*
