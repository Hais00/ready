// SPDX-License-Identifier: GPL-3.0-only
// Generate four synthetic, constant-colour reference packets with the project's
// pinned Metal encoder. No Vulkan loader, external service or hardware query.
#import <Metal/Metal.h>
#include "pyrowave_metal.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

int main() {
  @autoreleasepool {
    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
    if (!apple || ![apple.name hasPrefix:@"Apple"] || apple.isRemovable) return 1;
    pyrowave_device_create_info setup{};
    setup.mtl_device = (__bridge void *)apple;
    pyrowave_device device = nullptr;
    assert(pyrowave_device_create(&setup, &device) == PYROWAVE_SUCCESS);
    for (unsigned chroma : {420, 444}) for (unsigned red : {128, 192}) {
      pyrowave_encoder_create_info desc{};
      desc.device = device;
      desc.width = 640;
      desc.height = 360;
      desc.chroma = chroma == 420 ? PYROWAVE_CHROMA_SUBSAMPLING_420 : PYROWAVE_CHROMA_SUBSAMPLING_444;
      pyrowave_encoder encoder = nullptr;
      assert(pyrowave_encoder_create(&desc, &encoder) == PYROWAVE_SUCCESS);
      pyrowave_cpu_buffer input{};
      input.width = desc.width;
      input.height = desc.height;
      input.format = chroma == 420 ? PYROWAVE_CPU_BUFFER_FORMAT_YUV420P : PYROWAVE_CPU_BUFFER_FORMAT_YUV444P;
      // Full-range BT.709 for the guest's two explicit BGRA clears.
      double y = .2126 * red + .7152 * 64 + .0722 * 32;
      double values[] = {y, 127.5 + (32 - y) / 1.8556, 127.5 + (red - y) / 1.5748};
      std::vector<uint8_t> planes[3];
      for (int i = 0; i < 3; ++i) {
        int step = (chroma == 420 && i) ? 2 : 1;
        planes[i].assign((desc.width / step) * (desc.height / step), uint8_t(round(values[i])));
        input.data[i] = planes[i].data();
        input.row_stride_in_bytes[i] = desc.width / step;
        input.plane_size_in_bytes[i] = planes[i].size();
      }
      pyrowave_rate_control rate{512 * 1024};
      assert(pyrowave_encoder_encode_cpu(encoder, &input, &rate) == PYROWAVE_SUCCESS);
      size_t count = 0;
      std::vector<uint8_t> bytes(16 * 1024 * 1024);
      assert(pyrowave_encoder_compute_num_packets(encoder, bytes.size(), &count) == PYROWAVE_SUCCESS && count == 1);
      pyrowave_packet packet{};
      assert(pyrowave_encoder_packetize(encoder, &packet, bytes.size(), &count, bytes.data(), bytes.size()) == PYROWAVE_SUCCESS);
      char path[64];
      snprintf(path, sizeof(path), "frame-%u-%u.bin", chroma, red);
      FILE *file = fopen(path, "wb");
      assert(file && count == 1 && packet.offset == 0 && packet.size <= bytes.size());
      assert(fwrite(bytes.data(), 1, packet.size, file) == packet.size);
      assert(fclose(file) == 0);
      pyrowave_encoder_destroy(encoder);
    }
    pyrowave_device_destroy(device);
  }
}
