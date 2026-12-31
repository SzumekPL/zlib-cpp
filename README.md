<p align="center">
  <img width="439" src="docs/logo.svg" alt="zlib-cpp: zlib for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-6366f1?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/zlib-1.3.2-22d3ee?style=flat-square" alt="zlib 1.3.2">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 23 lines in C, 4 with zlib-cpp">

**The zlib you know, without the pain of C.**

A small C++17/C++23 wrapper for [zlib](https://github.com/madler/zlib) 1.3.2, the C library for deflate compression (zlib, gzip and raw deflate formats).

- **Easy:** one line to pack, one line to unpack.
- **Safe:** `z_stream` and `gzFile` close themselves.
- **Clear:** errors are values (`std::expected`), or exceptions with `zlib::orThrow`.
- **Small:** one header, C++17 or C++23.
- **Tested:** 55359 cases compared with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(zlib-cpp)
target_link_libraries(my_app PRIVATE zlib_cpp::zlib_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(zlib_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE zlib_cpp::zlib_cpp)
```

The install puts `zlib.h` and `zconf.h` in `include/zlib_cpp/` and names the zlib library `zlib_cpp_z`, so it does not overwrite a system zlib in the same folder.

</details>

### Step 2. Use it

```cpp
#include <zlib.hpp>
#include <iostream>
#include <string>

int main()
{
    const std::string text = "The cat sat on the mat. The cat sat on the mat.";
    auto packed = zlib::compress(text, zlib::Format::gzip, Z_BEST_COMPRESSION);
    if (!packed) {
        std::cerr << "error: " << packed.error().message << '\n';
        return 1;
    }
    auto back = zlib::decompress(*packed, zlib::Format::gzip, 1 << 20); // at most 1 MiB of output
    if (!back && back.error().code == zlib::errc::buf_error)
        std::cerr << "more than 1 MiB\n";
    // the same with an exception (std::system_error) instead of checking:
    const zlib::Bytes again = zlib::orThrow(zlib::decompress(*packed, zlib::Format::gzip));
    std::cout << text.size() << " -> " << packed->size() << " bytes: " << zlib::asText(again) << '\n';
}
```

## 📖 API

Everything is in the namespace `zlib`. The input can be any `std::string`, `std::string_view`, string literal,
or a `std::vector`, `std::array` or `span` of bytes, without a cast. `asText(bytes)` shows the result as text
(`std::string_view`). A constant `char` array counts as a whole, without one zero at the end.
The result is `zlib::Bytes` (`std::vector<std::uint8_t>`). In C++23, `zlib::span` and `zlib::expected` are
`std::span` and `std::expected`. In C++17 they are `nonstd::span` (span-lite) and `tl::expected`, with the same API.

| Call | What it does |
|---|---|
| `compress(data, format = Format::zlib, level = Z_DEFAULT_COMPRESSION)` | Compresses everything in one call. For the zlib format it gives the same bytes as `compress2`. |
| `decompress(data, format = Format::zlib, maxSize = SIZE_MAX)` | Unpacks a whole stream. gzip: all members, one after another (e.g. `cat a.gz b.gz`). |
| `Deflater::create(format, level)` | Compression in parts: `write(in, out)` adds to `out`, `flush(out)` pushes out everything written so far, `finish(out)` ends the stream. |
| `Inflater::create(format)` | Decompression in parts: `write(in, out, maxOut = SIZE_MAX)` returns `true` at the end of the stream (gzip: at the end of each member), `false` when it needs more data. |
| `crc32(data, prev = 0)`, `adler32(data, prev = 1)` | Checksums CRC-32 (gzip) and Adler-32 (zlib format). To continue with the next part of the data, pass the last result as `prev`. |
| `GzFile::open(path, mode)` | A `.gz` file: `read(buf)` returns the number of bytes (0 at the end), `write(data)`, `close()`. |
| `Result<T>` | `zlib::expected<T, zlib::Error>` |
| `orThrow(result)` | The value from `result`, or a `std::system_error` exception with the same code and text. |

<details>
<summary><b>Good to know: formats, levels, limits, closing files</b></summary>
<br>

- `Format`: `zlib` (zlib header and Adler-32), `gzip` (gzip header and CRC-32) or `raw` (only deflate).
- `level`: `Z_DEFAULT_COMPRESSION` or 0–9 (`Z_NO_COMPRESSION` … `Z_BEST_COMPRESSION`) from `zlib.h`.
- gzip: after a member there can only be another member. Other bytes (e.g. zeros added at the end of the file) give
  `Z_DATA_ERROR`. In the zlib and raw formats, bytes after the end of the stream are ignored.
- `Inflater` with gzip: give it all the data, do not stop at the first `true`, because another member may follow.
  The result after the last part tells you if the data is complete.
- `flush(out, mode = Z_SYNC_FLUSH)`: the other side of a connection can read everything written so far,
  and the output ends with the bytes `00 00 ff ff`. `Z_FULL_FLUSH` also lets a reader start decoding from this
  place, but the compression is worse. Other values go to `deflate` without changes.
- `mode` is the same as in `gzopen`: `"rb"`, `"wb"`, `"ab"`, `"wb9"` (level 9), `"wbT"` (no compression) and so on.
  If a file is not in the gzip format, `read` returns its bytes without changes.
- For data from outside, set the limit `maxSize` / `maxOut`: a few kilobytes can unpack to gigabytes.
- After writing, call `close()`. The destructor also closes the file, but it cannot report a write error.
  A failed `write` closes the file itself, and later calls return `Z_STREAM_ERROR`.
- `Deflater`, `Inflater` and `GzFile` free their resources themselves (`deflateEnd`, `inflateEnd`, `gzclose`).
  You can move them, but you cannot copy them.

</details>

## 🚨 Errors

`error().code` is a `std::error_code`. zlib codes (`Z_*`) have the category `zlib::category()` (`name()` is
`"zlib"`, the text comes from `zError`). Compare them with `zlib::errc`. File errors (`Z_ERRNO` in C) are `errno`
values in `std::generic_category()`. Compare them with `std::errc`. `error().message` is the text from zlib
(`z_stream.msg`, `gzerror`), or `code.message()` when zlib gives no text.

| `code ==` | When |
|---|---|
| `zlib::errc::data_error` | the data is damaged, cut or in another format |
| `zlib::errc::buf_error` | the output is bigger than `maxSize` / `maxOut`; a `.gz` file is cut in the middle of a stream |
| `zlib::errc::stream_error` | wrong level or format, wrong `mode`, reading from a file opened for writing (and the other way round), a closed or moved object |
| `zlib::errc::need_dict` | the stream needs a dictionary (dictionaries are not supported) |
| `zlib::errc::mem_error` | not enough memory |
| `std::errc::…` | a file error, e.g. `no_such_file_or_directory` |

## 🔍 Differences from the C API

The wrapper returns the same results as the C API. The test checks this mostly on bad data: 55359 cases
(33342 of them end with an error). It compares the output and the error codes with `compress2`, `uncompress`,
the `deflate`/`inflate` loops from the `zpipe.c` example (for gzip with `inflateReset` between members, as `zlib.h`
says), `deflate` with the same flushes, `crc32_z`/`adler32_z` and `gzopen`/`gzread`/`gzwrite`/`gzclose`.
The differences below are there on purpose. They are fixes:

<details>
<summary><b>Show all 13 differences</b></summary>
<br>

1. **A cut `.gz` file.** `gzread` reports it only in the call that reaches the end of the file, and the next call
   clears the error. In the test, a normal "read until 0" loop in C did not notice the cut in 580 of 673 files.
   The wrapper always returns `Z_BUF_ERROR` when zlib reports it. Some cuts zlib does not see at all: this happens
   when the data before the cut exactly fills the buffer, more often with data that compresses very well.
   `decompress` on the whole file finds every cut.
2. **Reading or writing in the wrong mode, after `close()` or on a moved object.** C returns -1 or 0,
   and `gzerror` says `Z_OK` (or the file no longer exists). The wrapper returns `Z_STREAM_ERROR`.
3. **Wrong `mode` in `open`.** C returns NULL and leaves an old `errno`, which shows the wrong reason.
   The wrapper returns `Z_STREAM_ERROR`.
4. **`close()` called twice.** In C this frees the memory twice. The wrapper returns `Z_STREAM_ERROR`.
5. **A stream with a dictionary.** `uncompress` says `Z_DATA_ERROR`, but `decompress` returns `Z_NEED_DICT`
   (the same as `inflate`).
6. **More than 4 GiB of data.** In C the counters are 32-bit and you must split the data yourself. The wrapper does
   it for you, and `crc32`/`adler32` use `crc32_z`/`adler32_z`, which take `size_t`. The test does not check this
   (it needs 4 GiB of memory).
7. **An empty `span` in `crc32`/`adler32`** returns the previous value. In C an empty buffer can be NULL, and for NULL
   `crc32`/`adler32` return the start value (0 / 1) and forget the earlier result.
8. **Bytes after the last gzip member that are not a member** (e.g. added zeros): `Z_DATA_ERROR`, the same as
   in an `inflate` loop with `inflateReset`. `gzread` skips them silently, and also skips a next member
   with a damaged header.
9. **A complete `.gz` file with a size divisible by 8192.** For such a file `gzerror` in zlib 1.3.2 reports
   `Z_BUF_ERROR`, as if the file was cut. The wrapper chooses another read buffer, so it reads the file correctly.
   This does not work for pipes, because their size cannot be checked.
10. **A failed `write`.** In C, `gzclose` still reads the buffer from the failed `gzwrite`, but this buffer may no
    longer exist. The wrapper closes the file at once, before `write` returns the error. It does the same when only
    a part was written (a full pipe in mode `N`): in C the next `gzwrite` then copies past the end of the buffer.
11. **A read error reported late.** `gzread` first gives the data and returns the error only in the next call,
    when `errno` may already be different. The wrapper remembers the right `errno`.
12. **Windows: a `.gz` file name outside ASCII** (e.g. `żółw.gz`). zlib 1.3.2 does not check if it could convert the
    name for its messages, and on an error it reads memory past the end of its copy. The wrapper opens such a file
    itself, and the error text has `<fd:3>` instead of the name.
13. **The text of `Z_STREAM_ERROR`.** In C, `strm->msg` can then come from an earlier call.
    The wrapper gives the text of this error.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer and a compiler with C++17 or newer. CMake downloads zlib with FetchContent
(git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds it as a static library.
It also downloads two headers that replace missing types in C++17:
[tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and
[span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR:
  GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan.
  After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if zlib has a newer release tag
  of the same shape as `GIT_TAG` (`v1.3.2` → `vX.Y.Z`). If yes, it updates `GIT_TAG`, builds, runs the tests and
  opens an issue `Upstream <tag>: tests passed/failed` (one for each release). You can also start it by hand
  (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- Not supported: dictionaries, `deflateParams`, other strategies, automatic zlib/gzip detection when unpacking,
  gzip header fields, `gzprintf`, `gzgets`, `gzseek` and your own allocators.

## 📄 License

zlib uses the zlib license, which is permissive: you can link it statically without extra conditions for your program.
The wrapper itself uses the MIT license (file `LICENSE`).

---

🤖 AI model used: Claude Opus 5.6 eXtra
