#!/bin/bash -eu
cd /tmp
git clone --branch v1.3.0 --recursive --depth 1 --shallow-submodules \
	https://github.com/jupp0r/prometheus-cpp
test "$(git -C prometheus-cpp rev-parse HEAD)" = e5fada43131d251e9c4786b04263ce98b6767ba5
mkdir prometheus-cpp/build
cd prometheus-cpp/build
cmake .. \
	-DCMAKE_INSTALL_PREFIX=/usr/local \
	-DCMAKE_BUILD_TYPE=Release \
	-DENABLE_TESTING=0
make -j$(nproc)
sudo make install

