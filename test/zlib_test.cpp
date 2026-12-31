#undef NDEBUG // keep asserts in Release builds
#include <zlib.hpp>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#ifdef __linux__
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/locking.h>
#endif
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// The wrapper must behave exactly like the C API, above all on bad input: same data, same Z_* codes.
// Deliberate differences (fixes), each one asserted below:
//  1. GzFile::read of a .gz file cut off mid-stream: Z_BUF_ERROR. C: gzread flags it only in the call
//     that reaches the cut and clears it in the next call, so the usual read-until-0 loop and
//     gzclose() often miss it. (A cut that gzread never flags is missed by the wrapper too.)
//  2. GzFile::read/write in the wrong mode, or on a closed or moved-from GzFile: Z_STREAM_ERROR.
//     C: -1 / 0 with gzerror() saying Z_OK (wrong mode), or a dangling / NULL gzFile.
//  3. GzFile::open with a bad mode: Z_STREAM_ERROR. C: NULL with errno left as it was (stale).
//  4. close() twice: Z_STREAM_ERROR, as gzclose(NULL) says. C: gzclose twice is a double free.
//  5. decompress of a zlib stream that needs a preset dictionary: Z_NEED_DICT (inflate's own code).
//     C uncompress: Z_DATA_ERROR.
//  6. Spans over 4 GiB (avail_in is 32-bit) and gz reads/writes over INT_MAX go in pieces;
//     crc32/adler32 take them whole (crc32_z, adler32_z). Not tested (needs 4 GiB).
//  7. crc32/adler32 of an empty span keep the previous value. C: a NULL buffer, which an empty span
//     may hold, returns the start value (0 / 1) whatever came before.
//  8. Not against the C inflate loop (same as it), but against gzread: bytes after the last gzip
//     member that are no member (e.g. zero padding) give Z_DATA_ERROR. gzread skips them silently,
//     and with them a next member whose header is damaged.
//  9. GzFile::read of a whole file whose size is a multiple of 8192, zlib's read buffer: no error.
//     C (1.3.2): Z_BUF_ERROR from gzerror() with the last data, as if the file were cut off.
// 10. GzFile after a failed write is closed. C: gzclose() goes on reading the caller's buffer.
// 11. GzFile::read keeps the errno of a read error that zlib reports one call later.
// 12. GzFile::open on Windows with a name outside ASCII: errors have a message, with "<fd:3>" for the name. C
//     (1.3.2) reads past the end of its copy of the name when that does not convert.
// 13. The message of a Z_STREAM_ERROR is its own. C: strm->msg still has the text of an earlier call.
// Not differences, translations: Inflater::write says false where inflate says Z_OK or Z_BUF_ERROR
// (needs more input) and true for Z_STREAM_END. Deflater::write/flush succeed with no bytes where a
// repeated deflate call says Z_BUF_ERROR (nothing to do). Error codes are std::error_code: a Z_* code
// is the same number in zlib::category() (expect() below); Z_ERRNO is the errno in generic_category().

namespace fs = std::filesystem;
using zlib::Bytes;
using zlib::Format;
using Span = zlib::span<const std::uint8_t>;

namespace {

int compared = 0, errors = 0, fixes = 0, cutFiles = 0, cutsMissedByC = 0;

constexpr Format badFormat = static_cast<Format>(7);
constexpr Format formats[] = {Format::zlib, Format::gzip, Format::raw, badFormat};
constexpr std::size_t unlimited = 1 << 20; // the C side's buffer when ours has no limit

// windowBits for the C side, written out here rather than taken from the wrapper.
int bits(Format f) { return f == Format::zlib ? 15 : f == Format::gzip ? 31 : f == Format::raw ? -15 : 99; }

struct Raw {
    int code; // Z_OK or the error the C API reports
    Bytes data;
    int inflateCode = Z_OK; // before uncompress() maps it
};

// The error_code the wrapper must give for a C return code (err: the errno C left, for Z_ERRNO).
std::error_code expect(int z, int err = 0)
{
    return z == Z_ERRNO ? std::error_code(err, std::generic_category()) : std::error_code(z, zlib::category());
}

void same(const zlib::Result<Bytes>& ours, const Raw& raw)
{
    ++compared;
    if (const int got = ours ? Z_OK : ours.error().code.value(); got != raw.code || (ours && *ours != raw.data))
        std::fprintf(stderr, "case %d: C says %d (%zu bytes), wrapper says %d (%zu bytes)\n", compared, raw.code,
                     raw.data.size(), got, ours ? ours->size() : 0);
    if (raw.code == Z_OK) {
        assert(ours && *ours == raw.data);
        return;
    }
    ++errors;
    assert(!ours && ours.error().code == expect(raw.code) && !ours.error().message.empty());
}

// One shot (step = SIZE_MAX): one deflate(Z_FINISH) with deflateBound room, as compress2() does.
// In steps: zpipe.c's def(), Z_FINISH with the last step, output 256 bytes at a time.
// (Level 0 sizes its stored blocks by the output room, so the room matters.)
Raw rawDeflate(Span in, Format f, int level, std::size_t step = SIZE_MAX)
{
    z_stream s{};
    int r = deflateInit2(&s, level, Z_DEFLATED, bits(f), 8, Z_DEFAULT_STRATEGY);
    if (r != Z_OK)
        return {r, {}};
    Bytes out, buf(step == SIZE_MAX ? deflateBound(&s, static_cast<uLong>(in.size())) : 256);
    std::size_t pos = 0;
    int flush;
    do {
        const std::size_t n = std::min(step, in.size() - pos);
        s.next_in = const_cast<Bytef*>(in.data() + pos);
        s.avail_in = static_cast<uInt>(n);
        pos += n;
        flush = pos == in.size() ? Z_FINISH : Z_NO_FLUSH;
        do {
            s.next_out = buf.data();
            s.avail_out = static_cast<uInt>(buf.size());
            r = deflate(&s, flush);
            out.insert(out.end(), buf.begin(), buf.end() - s.avail_out);
        } while (s.avail_out == 0);
    } while (flush != Z_FINISH);
    deflateEnd(&s);
    return {r == Z_STREAM_END ? Z_OK : r, out};
}

zlib::Result<Bytes> ourDeflate(Span in, Format f, int level, std::size_t step)
{
    auto d = zlib::Deflater::create(f, level);
    if (!d)
        return zlib::unexpected<zlib::Error>(d.error());
    Bytes out;
    for (std::size_t pos = 0; pos < in.size(); pos += step)
        if (auto r = d->write(in.subspan(pos, std::min(step, in.size() - pos)), out); !r)
            return zlib::unexpected<zlib::Error>(r.error());
    if (auto r = d->finish(out); !r)
        return zlib::unexpected<zlib::Error>(r.error());
    return out;
}

// uncompress() as in uncompr.c (zlib 1.3.2), but with inflateInit2 so it takes gzip and raw too.
// gzip: more input after a member's end is the next member, so inflateReset (zlib.h, inflateInit2).
Raw rawUncompress(Span in, Format f, std::size_t cap)
{
    z_stream s{};
    if (const int r = inflateInit2(&s, bits(f)); r != Z_OK)
        return {r, {}, r};
    const auto out = std::unique_ptr<std::uint8_t[]>(new std::uint8_t[cap + 1]); // +1: never NULL
    s.next_in = const_cast<Bytef*>(in.data());
    s.avail_in = static_cast<uInt>(in.size());
    s.next_out = out.get();
    s.avail_out = static_cast<uInt>(cap);
    int r;
    for (;;) {
        do
            r = inflate(&s, Z_NO_FLUSH);
        while (r == Z_OK);
        if (r != Z_STREAM_END || f != Format::gzip || s.avail_in == 0)
            break;
        assert(inflateReset(&s) == Z_OK);
    }
    bool inputLeft = s.avail_in != 0;
    if (f == Format::raw && r == Z_BUF_ERROR && s.avail_out == 0) { // no trailer: does inflate still hold output?
        Bytef* const end = s.next_out;
        Bytef more;
        s.next_out = &more;
        s.avail_out = 1;
        inflate(&s, Z_NO_FLUSH);
        inputLeft |= s.avail_out == 0;
        s.next_out = end;
    }
    Bytes data(out.get(), s.next_out); // not total_out: inflateReset zeroes it
    inflateEnd(&s);
    const int code = r == Z_STREAM_END                 ? Z_OK
                     : r == Z_NEED_DICT                ? Z_DATA_ERROR
                     : r == Z_BUF_ERROR && !inputLeft ? Z_DATA_ERROR
                                                       : r;
    return {code, std::move(data), r};
}

void sameDecompress(Span in, Format f, std::size_t cap)
{
    const Raw raw = rawUncompress(in, f, cap);
    if (f == Format::zlib) { // the copy above answers like the real uncompress()
        const auto out = std::unique_ptr<std::uint8_t[]>(new std::uint8_t[cap + 1]);
        uLongf n = static_cast<uLongf>(cap);
        assert(uncompress(out.get(), &n, in.data(), static_cast<uLong>(in.size())) == raw.code);
        assert(raw.code != Z_OK || Bytes(out.get(), out.get() + n) == raw.data);
    }
    const auto ours = zlib::decompress(in, f, cap == unlimited ? SIZE_MAX : cap);
    if (raw.inflateCode == Z_NEED_DICT) { // fix 5
        ++compared, ++errors, ++fixes;
        assert(raw.code == Z_DATA_ERROR && !ours && ours.error().code == zlib::errc::need_dict);
        return;
    }
    same(ours, raw);
}

// zpipe.c's inf(), compared after every step of input: same output so far, same end or error.
void sameInflate(Span in, Format f, std::size_t step)
{
    z_stream s{};
    const int init = inflateInit2(&s, bits(f));
    auto ours = zlib::Inflater::create(f);
    ++compared;
    if (init != Z_OK) {
        ++errors;
        assert(!ours && ours.error().code == expect(init));
        return;
    }
    assert(ours);
    Bytes rawOut, ourOut;
    bool failed = false;
    for (std::size_t pos = 0; pos == 0 || pos < in.size(); pos += step) {
        const Span chunk = in.subspan(pos, std::min(step, in.size() - pos));
        s.next_in = const_cast<Bytef*>(chunk.data());
        s.avail_in = static_cast<uInt>(chunk.size());
        int r;
        for (;;) {
            std::uint8_t buf[256];
            s.next_out = buf;
            s.avail_out = sizeof buf;
            r = inflate(&s, Z_NO_FLUSH);
            rawOut.insert(rawOut.end(), buf, buf + (sizeof buf - s.avail_out));
            if (r == Z_STREAM_END && f == Format::gzip && s.avail_in != 0)
                assert(inflateReset(&s) == Z_OK); // the next gzip member
            else if (r != Z_OK || s.avail_out != 0)
                break;
        }
        const auto o = ours->write(chunk, ourOut);
        assert(ourOut == rawOut);
        if (r == Z_OK || r == Z_BUF_ERROR || r == Z_STREAM_END) {
            assert(o && *o == (r == Z_STREAM_END));
        } else {
            failed = true;
            assert(!o && o.error().code == expect(r) && !o.error().message.empty());
        }
    }
    inflateEnd(&s);
    errors += failed; // one case per input, however many steps
}

// What a fresh C inflate reads from a stream that is not finished yet.
Bytes inflateSoFar(Span z, Format f, std::size_t expected)
{
    z_stream s{};
    assert(inflateInit2(&s, bits(f)) == Z_OK);
    Bytes out(expected + 1);
    s.next_in = const_cast<Bytef*>(z.data());
    s.avail_in = static_cast<uInt>(z.size());
    s.next_out = out.data();
    s.avail_out = static_cast<uInt>(out.size());
    const int r = inflate(&s, Z_SYNC_FLUSH);
    assert(r == Z_OK || r == Z_BUF_ERROR);
    out.resize(out.size() - s.avail_out);
    inflateEnd(&s);
    return out;
}

// Deflater write + flush(mode) per step against one C deflate(step, mode) call with room to spare.
// Each step also sends a repeated flush and two bad modes to both sides. Level 0 is left out: its
// stored blocks are sized by the output room, which differs between the two sides.
void sameFlush(Span in, Format f, int level, std::size_t step, zlib::span<const int> modes)
{
    z_stream s{};
    assert(deflateInit2(&s, level, Z_DEFLATED, bits(f), 8, Z_DEFAULT_STRATEGY) == Z_OK);
    auto d = zlib::Deflater::create(f, level);
    assert(d);
    Bytes rawOut, ourOut, buf(1 << 20);
    const auto deflateC = [&](Span part, int mode) {
        s.next_in = const_cast<Bytef*>(part.data());
        s.avail_in = static_cast<uInt>(part.size());
        s.next_out = buf.data();
        s.avail_out = static_cast<uInt>(buf.size());
        const int r = deflate(&s, mode);
        rawOut.insert(rawOut.end(), buf.begin(), buf.end() - s.avail_out);
        return r;
    };
    constexpr int bad[] = {-1, Z_TREES, 7, 99, INT_MIN, INT_MAX};
    std::size_t i = 0;
    for (std::size_t pos = 0; pos < in.size(); pos += step, ++i) {
        const Span part = in.subspan(pos, std::min(step, in.size() - pos));
        const int mode = modes[i % modes.size()];
        assert(deflateC(part, mode) == Z_OK && d->write(part, ourOut) && d->flush(ourOut, mode));
        assert(ourOut == rawOut);
        if (mode == Z_SYNC_FLUSH || mode == Z_FULL_FLUSH || mode == Z_PARTIAL_FLUSH) // readable so far
            assert(inflateSoFar(ourOut, f, pos + part.size()) == Bytes(in.begin(), in.begin() + pos + part.size()));
        if (mode == Z_SYNC_FLUSH || mode == Z_FULL_FLUSH)
            assert(ourOut.size() >= 4 && ourOut[ourOut.size() - 2] == 0xFF && ourOut[ourOut.size() - 1] == 0xFF);
        assert(deflateC({}, mode) == Z_BUF_ERROR && d->flush(ourOut, mode) && ourOut == rawOut); // repeated
        for (int b : {bad[i % 6], bad[(i + 3) % 6]}) {
            const auto e = d->flush(ourOut, b);
            assert(deflateC({}, b) == Z_STREAM_ERROR && !e && e.error().code == zlib::errc::stream_error && ourOut == rawOut);
        }
        compared += 4, errors += 2;
    }
    // The end: flush(Z_FINISH) is finish(); after it a flush fails on both sides.
    const auto fin = modes.size() == 1 ? d->flush(ourOut, Z_FINISH) : d->finish(ourOut);
    assert(deflateC({}, Z_FINISH) == Z_STREAM_END && fin && ourOut == rawOut);
    const auto late = d->flush(ourOut);
    assert(deflateC({}, Z_SYNC_FLUSH) == Z_STREAM_ERROR && !late && late.error().code == expect(Z_STREAM_ERROR));
    compared += 2, ++errors;
    assert(zlib::decompress(ourOut, f).value() == Bytes(in.begin(), in.end()));
    deflateEnd(&s);
}

// --- .gz files ---------------------------------------------------------------------------

gzFile rawOpen(const fs::path& p, const char* mode)
{
#ifdef _WIN32
    return gzopen_w(p.c_str(), mode);
#else
    return gzopen(p.c_str(), mode);
#endif
}

void writeFile(const fs::path& p, Span data)
{
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

Bytes readFile(const fs::path& p)
{
    Bytes data(fs::file_size(p));
    std::ifstream(p, std::ios::binary).read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return data;
}

// gzread over the same bytes in a file: the C reader that goes through every gzip member.
Raw gzreadBytes(Span bytes, const fs::path& p)
{
    writeFile(p, bytes);
    gzFile f = rawOpen(p, "rb");
    Raw raw{Z_OK, {}};
    std::uint8_t buf[4096];
    for (int n; (n = gzread(f, buf, sizeof buf)) > 0;)
        raw.data.insert(raw.data.end(), buf, buf + n);
    gzerror(f, &raw.code);
    gzclose(f);
    return raw;
}

void sameOpenError(const zlib::Result<zlib::GzFile>& ours, int rawErrno)
{
    ++compared, ++errors;
    assert(!ours && ours.error().code == expect(Z_ERRNO, rawErrno));
    assert(ours.error().message == ours.error().code.message());
}

// The usual C loop: gzread 1000 bytes until 0 or -1, then gzclose.
void sameGzRead(const fs::path& p)
{
    errno = 0;
    gzFile f = rawOpen(p, "rb");
    const int rawErrno = errno;
    auto ours = zlib::GzFile::open(p, "rb");
    if (!f)
        return sameOpenError(ours, rawErrno);
    assert(ours);

    Bytes rawData, ourData;
    std::uint8_t buf[1000];
    int n, code = Z_OK;
    bool sawCut = false; // zlib did flag "unexpected end of file" on the way
    while ((n = gzread(f, buf, sizeof buf)) > 0) {
        rawData.insert(rawData.end(), buf, buf + n);
        gzerror(f, &code);
        sawCut |= code == Z_BUF_ERROR;
    }
    const int readErrno = errno; // what Z_ERRNO from the failing gzread means
    gzerror(f, &code);
    sawCut |= code == Z_BUF_ERROR;
    const int rawCode = n < 0 ? code : gzclose(f);
    const int rawErrno2 = n < 0 ? readErrno : errno;
    if (n < 0)
        gzclose(f);

    zlib::Result<std::size_t> r;
    while ((r = ours->read(buf)) && *r > 0)
        ourData.insert(ourData.end(), buf, buf + *r);
    const auto closed = ours->close();

    ++compared;
    if (sawCut) { // fix 1
        ++errors, ++fixes, ++cutFiles;
        cutsMissedByC += rawCode == Z_OK;
        assert(rawCode == Z_OK || rawCode == Z_BUF_ERROR);
        assert(!r && r.error().code == zlib::errc::buf_error && !closed && closed.error().code == zlib::errc::buf_error);
        assert(std::equal(ourData.begin(), ourData.end(), rawData.begin(), rawData.end()) ||
               ourData.size() < rawData.size());
        return;
    }
    assert(ourData == rawData);
    if (rawCode == Z_OK) {
        assert(r && closed);
        return;
    }
    ++errors;
    const std::error_code want = expect(rawCode, rawErrno2);
    assert(n < 0 ? !r && r.error().code == want : !closed && closed.error().code == want);
}

// gzopen/gzwrite/gzclose in steps against GzFile; the two files must match byte for byte.
void sameGzWrite(Span data, const char* mode, std::size_t step, const fs::path& rawPath, const fs::path& ourPath)
{
    errno = 0;
    gzFile f = rawOpen(rawPath, mode);
    const int rawErrno = errno;
    auto ours = zlib::GzFile::open(ourPath, mode);
    if (!f)
        return sameOpenError(ours, rawErrno);
    assert(ours);
    for (std::size_t pos = 0; pos < data.size(); pos += step) {
        const Span part = data.subspan(pos, std::min(step, data.size() - pos));
        assert(gzwrite(f, part.data(), static_cast<unsigned>(part.size())) == static_cast<int>(part.size()));
        assert(ours->write(part));
    }
    assert(gzclose(f) == Z_OK && ours->close());
    ++compared;
    assert(readFile(rawPath) == readFile(ourPath));
}

Bytes text(std::size_t n)
{
    Bytes b;
    for (std::size_t i = 0; i < n; ++i)
        b.push_back(static_cast<std::uint8_t>("zlib round trip "[i % 16] + (i / 997) % 3));
    return b;
}

Bytes noise(std::size_t n)
{
    std::minstd_rand rng(42);
    Bytes b(n);
    for (auto& x : b)
        x = static_cast<std::uint8_t>(rng());
    return b;
}

// Text goes in without a cast and gives what C gives for the same bytes.
void testText(const fs::path& file)
{
    using zlib::Input;
    const std::string text = "plain text, plain text";
    const Bytes data(text.begin(), text.end());
    const char literal[] = "plain text, plain text"; // its NUL is not data
    const Bytes packed = rawDeflate(data, Format::zlib, 6).data;
    const auto crc = crc32_z(0, data.data(), data.size()), adler = adler32_z(1, data.data(), data.size());
    for (const Input in : {Input(text), Input(std::string_view(text)), Input(literal), Input(data), Input(Span(data))}) {
        assert(in.size() == text.size());
        assert(zlib::orThrow(zlib::compress(in, Format::zlib, 6)) == packed);
        assert(zlib::crc32(in) == crc && zlib::adler32(in) == adler);
    }
    assert(zlib::orThrow(zlib::compress("plain text, plain text", Format::zlib, 6)) == packed);
    assert(zlib::crc32("plain text, plain text") == crc && zlib::adler32(text) == adler);

    // What a span parameter took before still goes in: {ptr, size} and {first, last}.
    assert(zlib::crc32({data.data(), data.size()}) == crc && zlib::crc32({data.begin(), data.end()}) == crc);
    assert(zlib::crc32({data.data(), 0}, 5) == 5);

    Bytes out, back;
    auto d = zlib::orThrow(zlib::Deflater::create(Format::zlib, 6));
    assert(d.write(text.substr(0, 5), out) && d.finish(out, std::string_view(text).substr(5)) && out == packed);
    auto i = zlib::orThrow(zlib::Inflater::create());
    assert(zlib::orThrow(i.write(std::string(zlib::asText(packed)), back)) && back == data);
    back = zlib::orThrow(zlib::decompress(zlib::asText(packed)));
    assert(std::string(zlib::asText(back)) == text && zlib::asText(Bytes()).empty());

    const std::string zeros("a\0b", 3); // a NUL inside is data
    assert(Input(zeros).size() == 3 && Input(std::string()).empty() && Input().empty());
    assert(zlib::orThrow(zlib::compress(zeros, Format::zlib, 6)) == rawDeflate(Bytes{'a', 0, 'b'}, Format::zlib, 6).data);
    const struct {
        char text[3], after[2];
    } noNul = {{'a', 'b', 'c'}, {'d', '\0'}};
    assert(Input(noNul.text).size() == 3); // not read past its end
    assert(Input("a\0b").size() == 3 && Input("a\0").size() == 2 && Input("").empty()); // only the last NUL goes
    const Bytes none; // MSVC Debug: no look at the iterators of an empty vector
    assert(Input(none.begin(), none.end()).empty() && Input(none.begin(), none.size()).empty());
    static_assert(!std::is_constructible_v<Input, char*> && !std::is_constructible_v<Input, const char*> &&
                  !std::is_constructible_v<Input, std::nullptr_t>); // strlen on a buffer could read past its end
    static_assert(!std::is_constructible_v<Input, char (&)[8]> && std::is_constructible_v<Input, const char (&)[8]>);
    static_assert(!std::is_constructible_v<Input, std::vector<int>> && !std::is_constructible_v<Input, int>);

    auto w = zlib::orThrow(zlib::GzFile::open(file, "wb"));
    assert(w.write(text) && w.write("literal") && w.write(zeros) && w.close());
    gzFile f = gzopen(file.string().c_str(), "rb");
    char buf[64];
    const int n = gzread(f, buf, sizeof buf);
    assert(gzclose(f) == Z_OK && n >= 0 && std::string(buf, static_cast<std::size_t>(n)) == text + "literal" + zeros);
}

} // namespace

int main()
{
#ifdef _MSC_VER // failed checks print to stderr and exit; no "Debug Error!" / WER dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    for ([[maybe_unused]] int type : {_CRT_ASSERT, _CRT_ERROR}) { // debug CRT/STL checks (no-ops in Release)
        _CrtSetReportMode(type, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(type, _CRTDBG_FILE_STDERR);
    }
#endif

    Bytes all256;
    for (int i = 0; i < 256; ++i)
        all256.push_back(static_cast<std::uint8_t>(i));
    const std::vector<Bytes> inputs{{}, {'a'}, text(8000), all256, noise(100000), Bytes(200000, 0)};
    const int levels[] = {INT_MIN, -2, -1, 0, 1, 6, 9, 10, INT_MAX};

    // --- compress: every input x format x level, one shot and in steps ---------------------
    for (const Bytes& d : inputs) {
        Bytes c(compressBound(static_cast<uLong>(d.size())));
        uLongf n = static_cast<uLongf>(c.size());
        assert(compress(c.data(), &n, d.data(), static_cast<uLong>(d.size())) == Z_OK);
        c.resize(n);
        same(zlib::compress(d), {Z_OK, c}); // defaults = compress()

        for (Format f : formats)
            for (int level : levels) {
                const Raw raw = rawDeflate(d, f, level);
                if (f == Format::zlib) { // the reference is compress2() itself
                    Bytes c2(compressBound(static_cast<uLong>(d.size())));
                    uLongf n2 = static_cast<uLongf>(c2.size());
                    assert(compress2(c2.data(), &n2, d.data(), static_cast<uLong>(d.size()), level) == raw.code);
                    c2.resize(raw.code == Z_OK ? n2 : 0);
                    assert(raw.code != Z_OK || c2 == raw.data);
                }
                const auto ours = zlib::compress(d, f, level);
                same(ours, raw);
                if (ours) // round trip, and the gzip magic
                    assert(zlib::decompress(*ours, f).value() == d && (f != Format::gzip || ((*ours)[0] == 0x1f && (*ours)[1] == 0x8b)));
            }
        for (Format f : formats)
            for (int level : {-1, 1, 10})
                for (std::size_t step : {1, 7, 4096, 70000})
                    if (step > 1 || d.size() <= 10000)
                        same(ourDeflate(d, f, level, step), rawDeflate(d, f, level, step));
        // Level 0 in steps: stored blocks follow each side's output room, so check the round trip.
        for (Format f : {Format::zlib, Format::gzip, Format::raw})
            assert(zlib::decompress(ourDeflate(d, f, 0, 4096).value(), f).value() == d);
    }

    // --- decompress / Inflater: good streams, then cut, damaged, wrong format, over the limit -----
    for (Format f : {Format::zlib, Format::gzip, Format::raw})
        for (const Bytes& d : inputs) {
            const Bytes c = rawDeflate(d, f, 6).data;
            const std::size_t n = d.size();
            for (std::size_t cap : {unlimited, n + 1, n, n ? n - 1 : 0, std::size_t{0}})
                sameDecompress(c, f, cap);
            for (Format g : formats)
                if (g != f)
                    sameDecompress(c, g, unlimited);
            const std::size_t every = c.size() <= 400 ? 1 : c.size() / 31;
            for (std::size_t k = 0; k < c.size(); k += every) {
                sameDecompress(Span(c).first(k), f, unlimited);       // cut
                sameDecompress(Span(c).first(k), f, n / 2);           // cut and over the limit
                Bytes bad = c;
                bad[k] ^= static_cast<std::uint8_t>(1u << (k % 8)); // one bit flipped
                sameDecompress(bad, f, unlimited);
                sameDecompress(bad, Format::zlib, n / 2);             // damaged, maybe wrong format, limit
                if (c.size() <= 400)
                    sameInflate(bad, f, 3);
            }
            Bytes junk = c; // bytes after the end are ignored by both
            junk.insert(junk.end(), {0x1f, 0x8b, 0, 0xFF});
            sameDecompress(junk, f, unlimited);
            for (std::size_t step : {1, 7, 4096})
                if (step > 1 || c.size() <= 10000) {
                    sameInflate(c, f, step);
                    sameInflate(junk, f, step);
                }
        }
    { // A whole stream over any limit: Z_BUF_ERROR, never "cut off".
        const Bytes d(1000, 'a');
        for (Format f : {Format::zlib, Format::gzip, Format::raw})
            for (std::size_t cap = 0; cap < d.size(); ++cap) {
                assert(zlib::decompress(rawDeflate(d, f, 6).data, f, cap).error().code == zlib::errc::buf_error);
                ++compared, ++errors;
            }
    }
    // Never a stream, in every format.
    const std::vector<Bytes> garbage{{},           {0},          {0x78},     {0x78, 0x9c}, {0x1f, 0x8b},
                                     {0x1f, 0x8b, 8}, Bytes(64, 0), Bytes(64, 0xFF), noise(100)};
    for (const Bytes& g : garbage)
        for (Format f : formats) {
            for (std::size_t cap : {unlimited, std::size_t{0}, std::size_t{10}})
                sameDecompress(g, f, cap);
            sameInflate(g, f, 1);
        }

    // A zlib stream that needs a preset dictionary (fix 5 for decompress; Inflater says what inflate says).
    {
        z_stream s{};
        assert(deflateInit(&s, 6) == Z_OK);
        const Bytef dict[] = "round trip";
        assert(deflateSetDictionary(&s, dict, sizeof dict - 1) == Z_OK);
        const Bytes d = text(100);
        Bytes c(256);
        s.next_in = const_cast<Bytef*>(d.data());
        s.avail_in = static_cast<uInt>(d.size());
        s.next_out = c.data();
        s.avail_out = static_cast<uInt>(c.size());
        assert(deflate(&s, Z_FINISH) == Z_STREAM_END);
        c.resize(s.total_out);
        deflateEnd(&s);
        sameDecompress(c, Format::zlib, unlimited);
        sameInflate(c, Format::zlib, 5);
    }

    // Misuse of the streaming classes, against the same misuse of the C API.
    {
        Bytes out;
        auto d = zlib::Deflater::create();
        assert(d && d->finish(out));
        z_stream s{};
        assert(deflateInit(&s, Z_DEFAULT_COMPRESSION) == Z_OK);
        Bytef buf[64];
        s.next_out = buf;
        s.avail_out = sizeof buf;
        assert(deflate(&s, Z_FINISH) == Z_STREAM_END);
        const int afterFinish = deflate(&s, Z_NO_FLUSH);
        const int finishAgain = deflate(&s, Z_FINISH);
        deflateEnd(&s);
        const auto w = d->write(all256, out);
        assert(afterFinish == Z_STREAM_ERROR && !w && w.error().code == expect(afterFinish));
        assert(finishAgain == Z_STREAM_END && d->finish(out)); // C: still Z_STREAM_END
        compared += 2, ++errors;

        zlib::Deflater keep = std::move(*d); // moved-from: as deflate(NULL)
        const auto m = d->write(all256, out);
        assert(!m && m.error().code == expect(deflate(nullptr, Z_NO_FLUSH)));
        const auto mf = d->flush(out);
        assert(!mf && mf.error().code == expect(deflate(nullptr, Z_SYNC_FLUSH)));
        auto i = zlib::Inflater::create(Format::gzip);
        zlib::Inflater keepI = std::move(*i);
        const auto mi = i->write(all256, out);
        assert(!mi && mi.error().code == expect(inflate(nullptr, Z_NO_FLUSH)));
        compared += 3, errors += 3;
    }

    // --- crc32 / adler32 against crc32_z / adler32_z with a non-NULL buffer ------------------------
    {
        constexpr Bytef none = 0;
        // Start values, and sums no real data gives (Adler-32 halves at or over 65521).
        const std::uint32_t prevs[] = {0, 1, 0xFFFFFFFF, 65521, 0xFFF1FFF1, 0x12345678};
        for (const Bytes& d : inputs) {
            const Bytef* p = d.empty() ? &none : d.data();
            for (std::uint32_t prev : prevs) {
                assert(zlib::crc32(d, prev) == crc32_z(prev, p, d.size()));
                assert(zlib::adler32(d, prev) == adler32_z(prev, p, d.size()));
                compared += 2;
            }
            // The defaults are C's start values, and going on from a part gives the sum of the whole.
            const Span head = Span(d).first(d.size() / 3), tail = Span(d).subspan(d.size() / 3);
            assert(zlib::crc32(tail, zlib::crc32(head)) == crc32_z(crc32(0, nullptr, 0), p, d.size()));
            assert(zlib::adler32(tail, zlib::adler32(head)) == adler32_z(adler32(0, nullptr, 0), p, d.size()));
        }
        // fix 7: C's NULL buffer gives the start value even after other data
        assert(crc32(0x12345678, nullptr, 0) == 0 && zlib::crc32({}, 0x12345678) == 0x12345678);
        assert(adler32(0x12345678, nullptr, 0) == 1 && zlib::adler32({}, 0x12345678) == 0x12345678);
        compared += 2, fixes += 2;
    }

    // --- maxOut counts what out already holds, also over many write calls ----------------------------
    for (Format f : {Format::zlib, Format::gzip, Format::raw}) {
        const Bytes d = text(8000), z = rawDeflate(d, f, 6).data;
        for (const std::size_t maxOut : {std::size_t{0}, std::size_t{1}, std::size_t{5000}, d.size() - 1, d.size()}) {
            auto i = zlib::orThrow(zlib::Inflater::create(f));
            Bytes out;
            zlib::Result<bool> r = false;
            for (std::size_t pos = 0; r && pos < z.size(); ++pos)
                r = i.write(Span(z).subspan(pos, 1), out, maxOut);
            assert(maxOut == d.size() ? r && *r : !r && r.error().code == zlib::errc::buf_error);
            assert(out.size() == maxOut && std::equal(out.begin(), out.end(), d.begin()));
        }
    }

    // --- Fix 13: no message from an earlier call ----------------------------------------------------
    {
        Bytes out;
        auto d = zlib::orThrow(zlib::Deflater::create());
        assert(d.write("abc", out) && d.flush(out) && d.flush(out)); // the second one: "buffer error", no failure
        const auto e = d.flush(out, 99);
        assert(!e && e.error().code == zlib::errc::stream_error && e.error().message == e.error().code.message());
        ++fixes;
    }

    // --- Errors: zlib::errc and the "zlib" category against zlib's own codes and zError texts ------
    {
        static_assert(int(zlib::errc::need_dict) == Z_NEED_DICT && int(zlib::errc::stream_error) == Z_STREAM_ERROR &&
                      int(zlib::errc::data_error) == Z_DATA_ERROR && int(zlib::errc::mem_error) == Z_MEM_ERROR &&
                      int(zlib::errc::buf_error) == Z_BUF_ERROR && int(zlib::errc::version_error) == Z_VERSION_ERROR);
        assert(std::string_view(zlib::category().name()) == "zlib");
        for (int z : {INT_MIN, -7, Z_VERSION_ERROR, Z_BUF_ERROR, Z_MEM_ERROR, Z_DATA_ERROR, Z_STREAM_ERROR, Z_ERRNO,
                      Z_OK, Z_STREAM_END, Z_NEED_DICT, 3, INT_MAX}) { // every code, and none at both ends
            assert(zlib::category().message(z) == zError(z));
            ++compared;
        }
        const std::error_code dataError = zlib::errc::data_error;
        assert(dataError == expect(Z_DATA_ERROR) && dataError != std::errc::invalid_argument);

        // message: zlib's own text when it has one, else code.message().
        const Bytes badHeader{0x78, 0x00}; // fails zlib's header check
        z_stream s{};
        assert(inflateInit(&s) == Z_OK);
        s.next_in = const_cast<Bytef*>(badHeader.data());
        s.avail_in = 2;
        Bytef one;
        s.next_out = &one;
        s.avail_out = 1;
        assert(inflate(&s, Z_NO_FLUSH) == Z_DATA_ERROR);
        const std::string cText = s.msg;
        inflateEnd(&s);
        const auto e = zlib::decompress(badHeader);
        assert(!e && e.error().code == zlib::errc::data_error && e.error().message == cText);
        const auto lvl = zlib::Deflater::create(Format::zlib, 42); // deflateInit2 sets no msg
        assert(!lvl && lvl.error().code == zlib::errc::stream_error && lvl.error().message == "stream error");
        compared += 2, errors += 2;

        // orThrow: the value, or std::system_error with the same code (and zlib's text once).
        assert(zlib::orThrow(zlib::compress(all256)) == zlib::compress(all256).value());
        zlib::orThrow(zlib::Result<void>{});
        try {
            zlib::orThrow(zlib::decompress(badHeader));
            assert(false);
        } catch (const std::system_error& x) {
            assert(x.code() == zlib::errc::data_error && std::string_view(x.what()).find(cText) != std::string_view::npos);
        }
        try {
            zlib::orThrow(zlib::Deflater::create(Format::zlib, 42));
            assert(false);
        } catch (const std::system_error& x) {
            assert(x.code() == zlib::errc::stream_error && x.what() == x.code().message()); // not "stream error: stream error"
        }
        compared += 2, errors += 2;
    }

    // --- Deflater::flush against deflate() with the same flush sequence ---------------------------
    {
        const Bytes t = text(8000), n = noise(3000);
        const std::vector<std::vector<int>> seqs{
            {Z_SYNC_FLUSH}, {Z_FULL_FLUSH}, {Z_NO_FLUSH, Z_SYNC_FLUSH}, {Z_PARTIAL_FLUSH, Z_BLOCK, Z_FULL_FLUSH, Z_SYNC_FLUSH}};
        for (Format f : {Format::zlib, Format::gzip, Format::raw})
            for (int level : {-1, 1, 9})
                for (const auto& seq : seqs) {
                    sameFlush(all256, f, level, 1, seq);
                    sameFlush(t, f, level, 700, seq);
                    sameFlush(n, f, level, 1000, seq);
                }
    }

    // --- .gz files ----------------------------------------------------------------------------
    const fs::path dir = fs::temp_directory_path() / ("zlib_cpp_test_" + std::to_string(std::random_device{}()));
    assert(fs::create_directory(dir)); // new: two runs at once do not share it
    const fs::path rawGz = dir / "raw.gz", ourGz = dir / "our.gz", v = dir / "v.gz";

    // gzip members one after another (cat a.gz b.gz, bgzip): every one is read, as gzread does.
    {
        const Bytes a = text(8000), b = all256;
        const Bytes ma = rawDeflate(a, Format::gzip, 9).data, mb = rawDeflate(b, Format::gzip, 1).data,
                    m0 = rawDeflate({}, Format::gzip, 6).data;
        const auto join = [](std::initializer_list<Span> parts) {
            Bytes r;
            for (Span p : parts)
                r.insert(r.end(), p.begin(), p.end());
            return r;
        };
        const std::pair<Bytes, Bytes> good[] = { // members, their plain data
            {join({ma, mb}), join({a, b})}, {join({ma, m0, mb}), join({a, b})},
            {join({mb, ma, mb}), join({b, a, b})}, {join({m0, m0}), {}}};
        for (const auto& [z, plain] : good) {
            const Raw g = gzreadBytes(z, v);
            assert(g.code == Z_OK && g.data == plain);
            for (std::size_t cap : {unlimited, plain.size(), plain.size() ? plain.size() - 1 : 0, std::size_t{0}})
                sameDecompress(z, Format::gzip, cap);
            for (std::size_t step : {1, 7, 4096})
                sameInflate(z, Format::gzip, step);
        }
        // The second member cut or damaged anywhere.
        const Bytes ab = join({ma, mb});
        for (std::size_t k = ma.size(); k < ab.size(); ++k) {
            sameDecompress(Span(ab).first(k), Format::gzip, unlimited);
            Bytes bad = ab;
            bad[k] ^= static_cast<std::uint8_t>(1u << (k % 8));
            sameDecompress(bad, Format::gzip, unlimited);
            sameInflate(bad, Format::gzip, 5);
        }
        // Bytes after the last member that are no whole member: Z_DATA_ERROR, as in the C inflate loop.
        // gzread skips the ones whose gzip header fails at once (fix 8).
        const std::vector<std::pair<Bytes, bool>> tails{ // bytes, gzread skips them
            {Bytes(512, 0), true}, {{1, 2, 3}, true}, {rawDeflate(b, Format::zlib, 6).data, true}, {{0}, false},
            {{0x1f}, false}, {{0x1f, 0x8b}, false}, {{0x1f, 0x8b, 8}, false}, {Bytes(mb.begin(), mb.begin() + 40), false}};
        for (const auto& [tail, skipped] : tails) {
            const Bytes z = join({ab, tail});
            sameDecompress(z, Format::gzip, unlimited);
            sameInflate(z, Format::gzip, 3);
            const auto ours = zlib::decompress(z, Format::gzip);
            assert(!ours && ours.error().code == zlib::errc::data_error);
            if (skipped) {
                const Raw g = gzreadBytes(z, v);
                assert(g.code == Z_OK && g.data == join({a, b}));
                ++compared, ++errors, ++fixes;
            }
        }
    }

    for (const Bytes& d : inputs) {
        for (const char* mode : {"wb", "wb1", "wb9", "wbT"})
            for (std::size_t step : {std::size_t{7}, std::size_t{70000}})
                sameGzWrite(d, mode, step, rawGz, ourGz);
        sameGzWrite(d, "wb", 4096, rawGz, ourGz);
        const Bytes gz = readFile(rawGz);
        sameGzRead(rawGz);
        const std::size_t every = gz.size() <= 400 ? 1 : gz.size() / 31;
        for (std::size_t k = 0; k < gz.size(); k += every) {
            writeFile(v, Span(gz).first(k)); // cut
            sameGzRead(v);
            Bytes bad = gz; // one bit flipped
            bad[k] ^= static_cast<std::uint8_t>(1u << (k % 8));
            writeFile(v, bad);
            sameGzRead(v);
        }
        Bytes two = gz; // two members, then junk
        two.insert(two.end(), gz.begin(), gz.end());
        two.insert(two.end(), {1, 2, 3});
        writeFile(v, two);
        sameGzRead(v);
        writeFile(v, d); // not gzip at all: both copy it through
        sameGzRead(v);
    }
    // Fix 9: whole files whose size is a multiple of zlib's read buffer.
    for (const std::size_t size : {8192, 16384, 24576}) {
        Bytes d;
        std::size_t n = size - 60; // stored (level 0): the file grows byte by byte with the data
        do {
            d = noise(n++);
            auto w = zlib::GzFile::open(v, "wb0");
            assert(w && w->write(d) && w->close());
        } while (fs::file_size(v) < size);
        assert(fs::file_size(v) == size);
        for (const std::size_t room : {1000, 100000}) {
            auto r = zlib::GzFile::open(v, "rb");
            assert(r);
            Bytes got, buf(room);
            zlib::Result<std::size_t> k;
            while ((k = r->read(buf)) && *k > 0)
                got.insert(got.end(), buf.data(), buf.data() + *k);
            assert(k && r->close() && got == d);
        }
    }
    const auto failedWrite = [&](const fs::path& p, std::errc why, const char* mode = "wb") { // fix 10
        auto w = zlib::GzFile::open(p, mode);
        assert(w);
        const auto failed = w->write(noise(70000)), later = w->write(all256), closed = w->close();
        assert(!failed && failed.error().code == why);
        assert(!later && later.error().code == zlib::errc::stream_error);
        assert(!closed && closed.error().code == zlib::errc::stream_error);
        compared += 3, errors += 3, fixes += 2;
    };
    const auto failedClose = [&](const fs::path& p) { // a few bytes stay in zlib's buffer until the close
        gzFile f = rawOpen(p, "wb");
        assert(f && gzwrite(f, "small", 5) == 5);
        errno = 0;
        assert(gzclose(f) == Z_ERRNO && errno != 0);
        const std::error_code want = expect(Z_ERRNO, errno);
        auto w = zlib::GzFile::open(p, "wb");
        assert(w && w->write("small"));
        const auto closed = w->close();
        assert(!closed && closed.error().code == want);
        ++compared, ++errors;
    };
#ifdef __linux__
    failedWrite("/dev/full", std::errc::no_space_on_device);
    failedClose("/dev/full");
    { // A pipe takes 64 KiB, then no more (N: do not wait). C's next gzwrite would copy out of bounds.
        const fs::path fifo = dir / "fifo";
        assert(mkfifo(fifo.c_str(), 0600) == 0);
        const int reader = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK);
        assert(reader != -1);
        failedWrite(fifo, std::errc::resource_unavailable_try_again, "wbNT");
        ::close(reader);
    }
#elif defined(_WIN32) // another handle locks bytes of the file: read() and write() there fail
    {
        const Bytes d = noise(100000);
        writeFile(v, rawDeflate(d, Format::gzip, 6).data);
        int fd = -1;
        assert(_wsopen_s(&fd, v.c_str(), _O_RDWR | _O_BINARY, _SH_DENYNO, 0) == 0);
        assert(_lseek(fd, 50000, SEEK_SET) == 50000 && _locking(fd, _LK_NBLCK, 1000) == 0);
        auto r = zlib::GzFile::open(v, "rb"); // fix 11
        assert(r);
        std::uint8_t buf[1000];
        std::size_t got = 0;
        zlib::Result<std::size_t> n;
        while (errno = ENOENT, (n = r->read(buf)) && *n > 0) // errno as other code may leave it
            got += *n;
        assert(got > 0 && !n && n.error().code == std::errc::permission_denied);
        ++compared, ++errors, ++fixes;

        assert(_lseek(fd, 0, SEEK_SET) == 0 && _locking(fd, _LK_NBLCK, 1000) == 0);
        failedWrite(v, std::errc::permission_denied);
        failedClose(v);
        _close(fd);
    }
    { // Fix 12. Without an error C is safe with such a name too, so good files are compared with it.
        const fs::path p = dir / L"\u017c\u00f3\u0142w \u65e5\u672c.gz";
        assert(zlib::GzFile::open(p, "rb").error().code == std::errc::no_such_file_or_directory);
        for (const char* mode : {"wb", "ab", "wb9", "wbT", "abT", "rwb"})
            sameGzWrite(text(8000), mode, 700, rawGz, p);
        sameGzRead(p);
        sameGzWrite(all256, "wbx", 7, rawGz, p); // x: both files are there already
        assert(zlib::GzFile::open(p, "wbx").error().code == std::errc::file_exists);
        assert(zlib::GzFile::open(p, "rbx")); // x means nothing when reading
        const Bytes before = readFile(p);
        for (const char* mode : {"", "x", "+", "w+", "wG", "rT"}) // refused before the file is touched
            assert(zlib::GzFile::open(p, mode).error().code == zlib::errc::stream_error);
        assert(!before.empty() && readFile(p) == before);
        writeFile(p, Span(rawDeflate(noise(5000), Format::gzip, 6).data).first(3000));
        auto r = zlib::GzFile::open(p, "rb");
        Bytes buf(100000);
        const auto cut = r->read(buf);
        assert(!cut && cut.error().code == zlib::errc::buf_error);
        assert(cut.error().message.find("<fd:") == 0 && cut.error().message.find(">: unexpected end of file") <= 12);
        ++compared, ++errors, ++fixes;
    }
#endif
    // Paths and modes that cannot work.
    sameGzRead(dir / "missing.gz");
    assert(zlib::GzFile::open(dir / "missing.gz", "rb").error().code == std::errc::no_such_file_or_directory);
    sameGzRead(dir); // a directory
    sameGzWrite(all256, "wb", 7, dir / "no" / "such" / "dir.gz", dir / "no" / "such" / "dir.gz");
    sameGzWrite(all256, "wb", 7, dir, dir);
    for (const char* mode : {"", "x", "+", "r+", "w+", "b", "9", "T"}) { // fix 3
        errno = EACCES; // stale
        assert(!rawOpen(v, mode) && errno == EACCES); // C: NULL, and errno blames the old error
        const auto ours = zlib::GzFile::open(v, mode);
        ++compared, ++errors, ++fixes;
        assert(!ours && ours.error().code == zlib::errc::stream_error);
    }
    { // wrong mode, closed, moved-from (fixes 2 and 4)
        std::uint8_t buf[10];
        int code = -99;
        gzFile f = rawOpen(v, "wb");
        assert(gzread(f, buf, sizeof buf) == -1 && gzerror(f, &code) && code == Z_OK);
        assert(gzwrite(f, buf, 0) == 0 && gzerror(f, &code) && code == Z_OK); // empty write: no error
        gzclose(f);
        f = rawOpen(v, "rb");
        assert(gzwrite(f, buf, 1) == 0 && gzerror(f, &code) && code == Z_OK);
        assert(gzread(f, buf, 0) == 0 && gzerror(f, &code) && code == Z_OK); // empty read: no error
        gzclose(f);
        assert(gzread(nullptr, buf, 1) == -1 && gzwrite(nullptr, buf, 1) == 0 && !gzerror(nullptr, &code));

        auto w = zlib::GzFile::open(v, "wb");
        assert(w && w->write({}));
        auto r1 = w->read(buf);
        auto r = zlib::GzFile::open(v, "rb");
        assert(r && r->read(zlib::span<std::uint8_t>(buf, 0)).value() == 0);
        auto w1 = r->write(all256);
        assert(w->close() && r->close());
        auto r2 = w->read(buf);
        auto w2 = w->write(all256);
        auto c2 = w->close();
        zlib::GzFile moved = std::move(*r);
        auto r3 = r->read(buf);
        const auto streamError = [](const auto& res) {
            ++compared, ++errors, ++fixes;
            return !res && res.error().code == zlib::errc::stream_error && !res.error().message.empty();
        };
        assert(streamError(r1) && streamError(w1) && streamError(r2) && streamError(w2) && streamError(c2) &&
               streamError(r3));
        assert(gzclose(nullptr) == Z_STREAM_ERROR); // what close() twice says
    }
    testText(dir / "text.gz");
    fs::remove_all(dir);

    std::printf("compared %d cases, %d of them errors, %d deliberate differences\n", compared, errors, fixes);
    std::printf("cut .gz files: the C read loop missed the cut in %d of %d\n", cutsMissedByC, cutFiles);
    std::puts("all tests passed");
}
