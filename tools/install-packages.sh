#!/bin/bash
# Installs what building and testing cppfrontier needs on Ubuntu 26.04, as root.
# The continuous integration and the dev container use it.
set -e
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
  ca-certificates cmake g++ git ninja-build clang-21 libclang-21-dev llvm-21-dev \
  clang libclang-rt-21-dev patch perl python3 zstd
