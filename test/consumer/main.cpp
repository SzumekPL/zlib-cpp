#include <zlib.hpp>

int main()
{
    const zlib::Bytes data(1000, 'z');
    const auto packed = zlib::compress(data, zlib::Format::gzip);
    const auto back = packed ? zlib::decompress(*packed, zlib::Format::gzip) : packed;
    return back && *back == data ? 0 : 1;
}
