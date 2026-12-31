#pragma once
// C++17/C++23 RAII wrapper for zlib 1.3.2: one-shot compress/decompress, streaming Deflater/Inflater
// (zlib, gzip or raw deflate format) and .gz files.

#include <zlib.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#endif

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cerrno>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

// Outside the variant namespaces below: one category object for C++17 and C++23 code in one
// program, so their error codes compare equal.
namespace zlib {

// zlib's Z_* error codes, for comparing: e.code == zlib::errc::data_error.
enum class errc {
    need_dict = Z_NEED_DICT,
    stream_error = Z_STREAM_ERROR,
    data_error = Z_DATA_ERROR,
    mem_error = Z_MEM_ERROR,
    buf_error = Z_BUF_ERROR,
    version_error = Z_VERSION_ERROR,
};

// name() "zlib"; message() is zError()'s text.
inline const std::error_category& category() noexcept
{
    static const struct : std::error_category {
        const char* name() const noexcept override { return "zlib"; }
        std::string message(int c) const override { return zError(c); }
    } c{};
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

} // namespace zlib

namespace std {
template <>
struct is_error_code_enum<zlib::errc> : true_type {};
} // namespace std

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace zlib { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace zlib { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

// code: compare with zlib::errc (Z_* codes) or std::errc (file errors, from errno).
// message: zlib's own text (z_stream.msg, gzerror) when it gives one, else code.message().
struct Error {
    std::error_code code;
    std::string message;
};

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

enum class Format { zlib, gzip, raw };

using Bytes = std::vector<std::uint8_t>;

// What every function reads: a std::string, std::string_view or literal (without its NUL), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Not a char*: it may point to a buffer without a NUL. Say std::string_view(p) or std::string_view(p, n).
    template <class T, std::enable_if_t<!std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view> &&
                                            !std::is_convertible_v<const T&, const char*>, int> = 0>
    Input(const T& text) : Input(std::string_view(text), 0)
    {
    }

    // So that f({ptr, size}) and f({first, last}) work as with a span. An empty range is not handed on:
    // span-lite dereferences its first iterator, which MSVC Debug refuses.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(size == 0 ? Span() : Span(first, size))
    {
    }

    template <class It, class End, std::enable_if_t<!std::is_convertible_v<End, std::size_t> &&
                                                        std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first == last ? Span() : Span(first, last))
    {
    }

    // A literal or a constant array: all of it, except one NUL at the end. So also what follows the text in a
    // const char field[64]: the text alone is std::string_view(field, length).
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N), 0)
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

private:
    Input(std::string_view s, int) : Span(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()) {}
};

// Decompressed bytes as text, without a copy: std::string s(asText(bytes)). Valid as long as the bytes.
inline std::string_view asText(span<const std::uint8_t> bytes) noexcept
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

namespace detail {

// A Z_* return code as an error_code. Z_ERRNO (only file calls give it) becomes the errno they left.
inline std::error_code code(int z)
{
    if (z != Z_ERRNO)
        return {z, category()};
    return errno ? std::error_code(errno, std::generic_category()) : std::make_error_code(std::errc::io_error);
}

inline unexpected<Error> fail(int z, const char* msg = nullptr)
{
    const std::error_code c = code(z);
    return unexpected<Error>(Error{c, msg && *msg ? std::string(msg) : c.message()});
}

inline int windowBits(Format f)
{
    switch (f) {
    case Format::zlib: return MAX_WBITS;
    case Format::gzip: return MAX_WBITS + 16;
    case Format::raw: return -MAX_WBITS;
    }
    return 99; // not a Format: deflateInit2/inflateInit2 reject it with Z_STREAM_ERROR
}

// With Z_STREAM_ERROR zlib can leave the msg of an earlier call.
inline unexpected<Error> error(const z_stream& s, int z) { return fail(z, z == Z_STREAM_ERROR ? nullptr : s.msg); }

#ifdef _WIN32
// gzopen_w. Fix: it also copies the name as char for its messages. For a name that does not convert, zlib 1.3.2
// makes a copy without an end, and the next error reads past it. So for a name outside ASCII zlib gets only the open
// file, and its messages say "<fd:3>" instead of the name. Needs errno = 0; a bad mode leaves it so.
inline gzFile open(const wchar_t* path, const char* mode)
{
    bool ascii = true;
    for (const wchar_t* c = path; *c; ++c)
        ascii = ascii && *c < 128;
    if (ascii)
        return gzopen_w(path, mode);
    if (gzopen_w(L"", mode) || errno != ENOENT) // never opens: zlib checks the mode, then finds no such file
        return nullptr;
    int access = 0, exclusive = 0; // what gz_open makes of the mode
    for (const char* m = mode; *m; ++m)
        switch (*m) {
        case 'r': access = _O_RDONLY; break;
        case 'w': access = _O_WRONLY | _O_CREAT | _O_TRUNC; break;
        case 'a': access = _O_WRONLY | _O_CREAT | _O_APPEND; break;
        case 'x': exclusive = _O_EXCL; break;
        default: break;
        }
    if (access == _O_RDONLY)
        exclusive = 0;
    int fd = -1;
    if (_wsopen_s(&fd, path, access | exclusive | _O_BINARY, _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0)
        return nullptr;
    const gzFile f = gzdopen(fd, mode);
    if (!f)
        _close(fd);
    return f;
}
#else
inline gzFile open(const char* path, const char* mode) { return gzopen(path, mode); }
#endif

// pump()'s result without its Z_* code, for the calls that only report success or the error.
inline Result<void> drop(const Result<int>& r)
{
    if (!r)
        return unexpected<Error>(r.error());
    return {};
}

// Runs fn (deflate/inflate) over all of `in`, appending output to `out`.
// Returns Z_STREAM_END at the end of the stream, Z_OK when all input is used up before that.
// chunk = output room for the first call; then it doubles up to 64K, so small writes stay cheap.
template <class Fn>
Result<int> pump(z_stream* ps, span<const std::uint8_t> in, Bytes& out, int flush, Fn fn,
                 std::size_t maxOut = SIZE_MAX, uInt chunk = 256)
{
    if (!ps) // moved-from object: what deflate/inflate say for a NULL stream
        return fail(Z_STREAM_ERROR);
    z_stream& s = *ps;
    s.avail_in = 0; // drop leftovers (e.g. bytes after stream end) that point into an old buffer
    for (;;) {
        if (s.avail_in == 0 && !in.empty()) { // avail_in is 32-bit: feed big spans in pieces
            const auto n = std::min<std::size_t>(in.size(), UINT_MAX);
            s.next_in = const_cast<Bytef*>(in.data());
            s.avail_in = static_cast<uInt>(n);
            in = in.subspan(n);
        }
        const bool lastInput = in.empty();
        const auto old = out.size();
        // Never more room than maxOut leaves, as uncompress() does. Zero room still lets zlib read
        // input that makes no output (e.g. the trailer).
        const uInt room = old >= maxOut ? 0 : static_cast<uInt>(std::min<std::size_t>(chunk, maxOut - old));
        out.resize(old + room);
        Bytef none;
        s.next_out = room ? out.data() + old : &none; // next_out must not be NULL
        s.avail_out = room;
        const int r = fn(&s, lastInput ? flush : Z_NO_FLUSH);
        out.resize(out.size() - s.avail_out);

        if (r == Z_STREAM_END)
            return r;
        if (r != Z_OK && r != Z_BUF_ERROR)
            return error(s, r);
        // All input used: done until the caller has more (Z_FINISH must reach Z_STREAM_END).
        // Z_BUF_ERROR = "no progress possible", only fine in that state or at the limit (zlib.h).
        const bool inputUsed = lastInput && s.avail_in == 0 && flush != Z_FINISH;
        if (inputUsed && (s.avail_out != 0 || (r == Z_BUF_ERROR && room == 0)))
            return Z_OK; // at the limit too: like uncompress(), a cut stream wins over the limit
        if (r == Z_BUF_ERROR)
            return room == 0 ? fail(Z_BUF_ERROR) : error(s, r); // room 0: over maxOut
        chunk = chunk >= 32 * 1024 ? 64 * 1024 : chunk * 2;
    }
}

} // namespace detail

// Streaming compressor. Owns a z_stream (deflateEnd on destruction); move-only.
// In write/finish (and Inflater::write) `in` must not be a view of `out`: growing out moves its bytes.
class Deflater {
public:
    // level: Z_DEFAULT_COMPRESSION or 0..9. Fails with Z_STREAM_ERROR on a bad level.
    static Result<Deflater> create(Format format = Format::zlib, int level = Z_DEFAULT_COMPRESSION)
    {
        auto s = std::make_unique<z_stream>(); // zeroed: zalloc/zfree/opaque = Z_NULL
        if (int r = deflateInit2(s.get(), level, Z_DEFLATED, detail::windowBits(format), 8,
                                 Z_DEFAULT_STRATEGY);
            r != Z_OK)
            return detail::error(*s, r); // zlib frees its own state on init failure
        return Deflater(s.release());
    }

    // Appends compressed bytes for `in` to `out` (zlib may hold some back until finish()).
    Result<void> write(Input in, Bytes& out)
    {
        return detail::drop(detail::pump(s_.get(), in, out, Z_NO_FLUSH, deflate));
    }

    // Sends out everything written so far, so the other side can decode it now: Z_SYNC_FLUSH ends
    // with 00 00 ff ff; Z_FULL_FLUSH also lets decoding restart here, at some cost in compression.
    // Any other mode goes to deflate() as it is (Z_FINISH ends the stream, a bad one: Z_STREAM_ERROR).
    Result<void> flush(Bytes& out, int mode = Z_SYNC_FLUSH)
    {
        // 64K room at once: if the room runs out right at the marker, deflate writes it twice (zlib.h).
        return detail::drop(detail::pump(s_.get(), {}, out, mode, deflate, SIZE_MAX, 64 * 1024));
    }

    // Compresses `last`, flushes everything and writes the stream trailer; no writes after this.
    // Output room starts at deflateBound, as in compress2(): level 0 sizes its stored blocks by
    // that room (deflate.c), so compress() gives the same bytes as compress2().
    Result<void> finish(Bytes& out, Input last = {})
    {
        const uLong bound = deflateBound(s_.get(), static_cast<uLong>(std::min<std::size_t>(last.size(), UINT_MAX)));
        return detail::drop(detail::pump(s_.get(), last, out, Z_FINISH, deflate, SIZE_MAX,
                                         static_cast<uInt>(std::clamp<uLong>(bound, 256, UINT_MAX))));
    }

private:
    struct End {
        void operator()(z_stream* s) const noexcept
        {
            deflateEnd(s);
            delete s;
        }
    };
    explicit Deflater(z_stream* s) noexcept : s_(s) {}
    std::unique_ptr<z_stream, End> s_; // on the heap: zlib keeps a pointer back to the z_stream
};

// Streaming decompressor. Owns a z_stream (inflateEnd on destruction); move-only.
class Inflater {
public:
    // raw: accepts data made with any window size.
    static Result<Inflater> create(Format format = Format::zlib)
    {
        auto s = std::make_unique<z_stream>();
        if (int r = inflateInit2(s.get(), detail::windowBits(format)); r != Z_OK)
            return detail::error(*s, r);
        return Inflater(s.release(), format);
    }

    // Appends decompressed bytes for `in` to `out`. Returns true once the end of the compressed
    // stream is reached, false if more input is needed. gzip: bytes after a member must be the next
    // member (concatenated .gz files, bgzip), as RFC 1952 and zlib.h ask; true at the end of each.
    // zlib and raw: bytes after the end are ignored.
    // Errors: Z_DATA_ERROR (corrupt input; message from zlib), Z_NEED_DICT (dictionaries not
    // supported), Z_BUF_ERROR when the output would pass maxOut (out keeps what fit; set a limit
    // for untrusted input). maxOut counts what out already holds. After an error start over with a
    // new Inflater: the unread rest of `in` is gone.
    Result<bool> write(Input in, Bytes& out, std::size_t maxOut = SIZE_MAX)
    {
        for (;;) {
            const auto r = detail::pump(s_.get(), in, out, Z_NO_FLUSH, inflate, maxOut);
            if (!r)
                return unexpected<Error>(r.error());
            if (*r != Z_STREAM_END) {
                // Fix: raw has no trailer, so at the limit "all input used" can also mean that inflate
                // still holds output. Room for one more byte tells.
                if (Bytes more; format_ == Format::raw && out.size() >= maxOut) {
                    if (const auto p = detail::pump(s_.get(), {}, more, Z_NO_FLUSH, inflate, 1); !p)
                        return unexpected<Error>(p.error());
                    if (!more.empty())
                        return detail::fail(Z_BUF_ERROR);
                }
                return false;
            }
            // pump leaves next_in right after the member's end; the rest of `in` is unread.
            const auto used = in.empty() ? 0 : static_cast<std::size_t>(s_->next_in - in.data());
            if (format_ != Format::gzip || used == in.size())
                return true;
            in = in.subspan(used);
            if (const int e = inflateReset(s_.get()); e != Z_OK)
                return detail::error(*s_, e);
        }
    }

private:
    struct End {
        void operator()(z_stream* s) const noexcept
        {
            inflateEnd(s);
            delete s;
        }
    };
    Inflater(z_stream* s, Format format) noexcept : s_(s), format_(format) {}
    std::unique_ptr<z_stream, End> s_;
    Format format_;
};

inline Result<Bytes> compress(Input data, Format format = Format::zlib, int level = Z_DEFAULT_COMPRESSION)
{
    auto d = Deflater::create(format, level);
    if (!d)
        return unexpected<Error>(d.error());
    Bytes out;
    if (auto r = d->finish(out, data); !r)
        return unexpected<Error>(r.error());
    out.shrink_to_fit(); // the buffer was sized for the input; the output is usually far smaller
    return out;
}

// data must hold one whole stream (gzip: whole members, all read). Truncated input fails with
// Z_DATA_ERROR, as uncompress() does.
inline Result<Bytes> decompress(Input data, Format format = Format::zlib, std::size_t maxSize = SIZE_MAX)
{
    auto inf = Inflater::create(format);
    if (!inf)
        return unexpected<Error>(inf.error());
    Bytes out;
    auto done = inf->write(data, out, maxSize);
    if (!done)
        return unexpected<Error>(done.error());
    if (!*done)
        return detail::fail(Z_DATA_ERROR); // cut off
    return out;
}

// CRC-32 (gzip's checksum) and Adler-32 (the zlib format's) of data; pass a previous result to go on
// over more data. An empty span keeps the previous value: C reads a NULL buffer (which an empty span
// may hold) as "return the start value", so it never gets one.
static_assert(sizeof(z_size_t) == sizeof(std::size_t)); // crc32_z/adler32_z take any span size whole
namespace detail { inline constexpr Bytef noBytes[1] = {}; }

inline std::uint32_t crc32(Input data, std::uint32_t crc = 0)
{
    return static_cast<std::uint32_t>(::crc32_z(crc, data.empty() ? detail::noBytes : data.data(), data.size()));
}

inline std::uint32_t adler32(Input data, std::uint32_t adler = 1)
{
    return static_cast<std::uint32_t>(::adler32_z(adler, data.empty() ? detail::noBytes : data.data(), data.size()));
}

// A .gz file (gzclose on destruction); move-only. Call close() after writing to see write errors.
class GzFile {
public:
    // mode as for gzopen: "rb", "wb", "ab", "wb9" (level 9), ...
    // Reading a file that is not gzip returns its bytes unchanged (zlib's transparent mode).
    static Result<GzFile> open(const std::filesystem::path& path, const char* mode)
    {
        errno = 0;
        const gzFile f = detail::open(path.c_str(), mode);
        if (!f) // errno was cleared above, so a stale one is never reported; none: a bad mode
            return detail::fail(errno ? Z_ERRNO : Z_STREAM_ERROR);
        // Fix: zlib 1.3.2 reports a whole file as cut off when its size is a multiple of the read
        // buffer (it looks for another member before it has seen the end), so take a size that is not.
        std::error_code noSize; // e.g. a pipe: keeps zlib's default
        const auto size = std::filesystem::file_size(path, noSize);
        unsigned buffer = 8192; // zlib's default
        while (!noSize && size != 0 && size % buffer == 0)
            ++buffer;
        gzbuffer(f, buffer);
        return GzFile(f);
    }

    // Reads up to buf.size() uncompressed bytes; returns the count, 0 at end of file.
    // A file cut off in the middle of a gzip stream fails with Z_BUF_ERROR as soon as zlib reaches
    // the cut, which can be before all the readable bytes were returned. Not every cut is seen: if the
    // data before it just fills the output buffer (more likely the better it compresses), gzread says
    // end of file. decompress() sees them all.
    Result<std::size_t> read(span<std::uint8_t> buf)
    {
        errno = errno_; // fix: with data to return, zlib reports a read error only in the next call
        const int n = gzread(f_.get(), buf.data(), static_cast<unsigned>(std::min<std::size_t>(buf.size(), INT_MAX)));
        // zlib sets Z_BUF_ERROR only in the gzread that hits the cut and clears it in the next one
        // (gzread.c, zlib 1.3.2), so look after every call.
        int code = Z_OK;
        gzerror(f_.get(), &code);
        if (code == Z_ERRNO)
            errno_ = errno;
        if (n < 0 || code == Z_BUF_ERROR)
            return error();
        return static_cast<std::size_t>(n);
    }

    // After a failed write the file is closed; later calls give Z_STREAM_ERROR.
    Result<void> write(Input data)
    {
        while (!data.empty()) {
            const int n = static_cast<int>(std::min<std::size_t>(data.size(), INT_MAX));
            if (gzwrite(f_.get(), data.data(), static_cast<unsigned>(n)) != n) {
                int z = Z_OK;
                gzerror(f_.get(), &z);
                if (z == Z_OK) // wrong mode or closed: nothing was taken, stay open
                    return error();
                // Fix: zlib still points into data, also after a part was written (a full pipe, mode
                // "N"), and the next gzwrite or gzclose would read on from there. Close while data is
                // alive, even if making the error throws.
                GzFile failed = std::move(*this);
                return failed.error();
            }
            data = data.subspan(static_cast<std::size_t>(n));
        }
        return {};
    }

    // Flushes and closes; reports errors the destructor would swallow. The object is empty after.
    Result<void> close()
    {
        if (int r = gzclose(f_.release()); r != Z_OK)
            return detail::fail(r);
        return {};
    }

private:
    unexpected<Error> error()
    {
        int z = Z_OK;
        const char* msg = gzerror(f_.get(), &z); // closed/moved-from: NULL, z untouched
        // gzread/gzwrite in the wrong mode (or on no file) fail without recording an error.
        return z == Z_OK ? detail::fail(Z_STREAM_ERROR) : detail::fail(z, msg);
    }

    struct Close {
        void operator()(gzFile f) const noexcept { gzclose(f); }
    };
    explicit GzFile(gzFile f) noexcept : f_(f) {}
    std::unique_ptr<gzFile_s, Close> f_;
    int errno_ = 0; // of the last read error
};

}} // namespace zlib::cxx23 or zlib::cxx17
