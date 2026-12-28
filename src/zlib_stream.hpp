#ifndef NIL_ZLIB_STREAM_HPP
#define NIL_ZLIB_STREAM_HPP

#ifdef NIL_ENABLE_ZLIB
#include <zlib.h>
#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

namespace ny::detail {
inline std::vector<char> bounded_zlib(const std::vector<char> &input, std::size_t limit, bool compress) {
  struct Codec {
    z_stream stream {};
    bool encoding;
    explicit Codec(bool encoding) : encoding(encoding) {
      const int status = encoding ? deflateInit(&stream, Z_DEFAULT_COMPRESSION) : inflateInit(&stream);
      if (status != Z_OK) throw std::runtime_error("could not initialize zlib");
    }
    ~Codec() { if (encoding) deflateEnd(&stream); else inflateEnd(&stream); }
  } codec(compress);
  auto &stream = codec.stream;
  stream.next_in = reinterpret_cast<z_const Bytef *>(const_cast<char *>(input.data()));
  stream.avail_in = static_cast<uInt>(input.size());
  std::vector<char> output;
  std::array<char, 32768> window {};
  for (;;) {
    // A one-byte probe at the exact cap distinguishes a complete stream from
    // one which would produce more data. Never append that probe to output.
    const auto capacity = static_cast<uInt>(std::min(window.size(), limit - output.size() + 1));
    stream.next_out = reinterpret_cast<Bytef *>(window.data());
    stream.avail_out = capacity;
    const auto previous_input = stream.avail_in;
    const int status = compress ? deflate(&stream, Z_FINISH) : inflate(&stream, Z_NO_FLUSH);
    const auto produced = capacity - stream.avail_out;
    if (produced > limit - output.size()) throw std::runtime_error("output exceeds the size limit");
    output.insert(output.end(), window.data(), window.data() + produced);
    if (status == Z_STREAM_END && stream.avail_in == 0) return output;
    if (status != Z_OK || (produced == 0 && stream.avail_in == previous_input))
      throw std::runtime_error("invalid, incomplete or trailing zlib data");
  }
}
} // namespace ny::detail
#endif

#endif
