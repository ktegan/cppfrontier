# cppfrontier compiled, with the tools to build it. Built from the repository's root.
FROM ubuntu:26.04 AS tools
COPY tools/install-packages.sh /tmp/
RUN /tmp/install-packages.sh && rm -rf /tmp/install-packages.sh /var/lib/apt/lists/*

FROM tools AS build
COPY . /opt/cppfrontier
WORKDIR /opt/cppfrontier
RUN cmake -B build -G Ninja -DBUILD_TESTING=OFF -DCMAKE_EXE_LINKER_FLAGS=-s \
  && cmake --build build --target cppfrontier-bin cppfrontier-lsp

# The compiler finds its runtime and precompiled headers at the paths it was built with.
FROM tools
RUN apt-get update && apt-get install -y --no-install-recommends curl gdb less nano openssh-client sudo \
  && rm -rf /var/lib/apt/lists/* \
  && echo 'ubuntu ALL=(ALL) NOPASSWD:ALL' > /etc/sudoers.d/ubuntu
COPY --from=build /opt/cppfrontier/runtime /opt/cppfrontier/runtime
COPY --from=build /opt/cppfrontier/build/clang-pch /opt/cppfrontier/build/clang-pch
COPY --from=build /opt/cppfrontier/build/cppfrontier /opt/cppfrontier/build/cppfrontier-lsp /usr/local/bin/
USER ubuntu
