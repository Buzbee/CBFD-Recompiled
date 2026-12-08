// GLideN64 texture packs (issue #63): a texture cache (.htc) or storage (.hts) in the mods folder (put
// there, or installed from the Mods menu, whose installer copies it in) is converted, when the player
// agrees, into a Rice-named PNG texture pack: <name>#<crc>#<format>#<size>[#<palette crc>]_all.png and an
// rt64.json whose auto path is Rice. RT64 (rt64.patch, hle/rt64_rice_hash.cpp) works out each texture's
// Rice hash as the game loads it and uses the pack's file for it, so the pack needs no dumped database.
//
// When the launcher opens or the Mods menu rescans, each pack not yet converted gets prompts (recompui's,
// which the controller navigates, as in the Mods menu): Convert? Yes / No; Upscale the textures? No
// upscale / 2x / 4x (4x is large: a big pack can take hours and many GB); Output? A texture pack folder
// (beside the pack, with a mod.json, ready for the mods folder) / an RT64 texture pack file (.rtz, a
// stored zip, ZIP64 when large). Upscaling is bicubic (Catmull-Rom). "No" is remembered in
// gliden64_packs.json in the mods folder with the pack's size and time, as is a conversion, so a changed
// file is asked about again. Conversion runs on worker threads while the main thread shows the progress,
// then has the runtime open the packs (turning a new one on, as any new mod). A folder unpacked by an
// earlier version (gliden64_pack.json in it) counts as converted.
//
// The .htc format (GLideN64, src/GLideNHQ/TxCache.cpp, TxMemoryCache): a gzip stream of an int32
// version (0x08000000; older caches, without the textures' N64 format and size, start with the config
// instead, and have no version or format: each texture is then written under every format and size it
// could have, as the name has them, and RT64 uses the one that matches, so such a pack is larger), an int32 config, then per texture: uint64 checksum (low word the
// texture's Rice CRC, high word its palette's), uint32 width and height, uint32 GL format (bit 31: the
// data is zlib-compressed), uint16 GL texture format, uint16 GL pixel type, uint8 is_hires, uint16 N64
// format (low byte) and size (high byte), uint32 data size, then the data. RGBA8, RGB8, 4444, 5551, 565
// and S3TC (DXT1/3/5) textures are converted. tools/texture_packs/gliden64_to_rt64.py converts the same
// packs to a database-based pack instead, from textures dumped while playing.
//
// GLideN64's texture storage (.hts, TxFileStorage) holds the same textures, read as they're needed: not
// gzipped. An int32 version (the same; older storages start with the config, as above), an
// int32 config, an int64 offset of the index; the textures as the .htc's, without their checksums; then,
// at the offset, the index: an int32 count, and per texture its uint64 checksum and an int64 whose low 48
// bits are its offset.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// Before librecomp/mods.hpp, which includes miniz without its compression (MINIZ_NO_DEFLATE_APIS); the
// library has it.
#include "miniz.h"
#include "json/json.hpp"
#include "librecomp/mods.hpp"
#include "recompui/recompui.h"
#include "ultramodern/ultramodern.hpp"

#include "conker.hpp"

namespace {
    constexpr int32_t htc_version = 0x08000000;
    constexpr uint32_t gl_texfmt_gz = 0x80000000;
    constexpr uint16_t gl_unsigned_byte = 0x1401;
    const char* const source_record = "gliden64_pack.json";
    const char* const rom_name = "CONKER BFD";

    // Reads a gzip file's (first member's) data, with miniz's raw inflate.
    class GzipReader {
    public:
        explicit GzipReader(const std::filesystem::path& path) : file(path, std::ios::binary), in(1 << 20) {
            std::memset(&stream, 0, sizeof(stream));
            uint8_t header[10];
            if (!file.read(reinterpret_cast<char*>(header), sizeof(header)) || header[0] != 0x1F || header[1] != 0x8B || header[2] != 8) {
                return;
            }
            const uint8_t flags = header[3];
            if (flags & 0x04) { // FEXTRA
                uint8_t length[2];
                file.read(reinterpret_cast<char*>(length), 2);
                file.ignore(length[0] | (length[1] << 8));
            }
            for (uint8_t zero_terminated : { uint8_t(0x08), uint8_t(0x10) }) { // FNAME, FCOMMENT
                if (flags & zero_terminated) {
                    char c;
                    while (file.get(c) && c != 0) {
                    }
                }
            }
            if (flags & 0x02) { // FHCRC
                file.ignore(2);
            }
            ok = file.good() && mz_inflateInit2(&stream, -MZ_DEFAULT_WINDOW_BITS) == MZ_OK;
            initialized = ok;
        }

        ~GzipReader() {
            if (initialized) {
                mz_inflateEnd(&stream);
            }
        }

        // False at the end of the data, or on an error (see failed()).
        bool read(void* destination, size_t size) {
            if (!ok) {
                return false;
            }
            stream.next_out = static_cast<unsigned char*>(destination);
            stream.avail_out = (unsigned int)size;
            while (stream.avail_out > 0) {
                if (ended) {
                    return false;
                }
                if (stream.avail_in == 0) {
                    file.read(reinterpret_cast<char*>(in.data()), in.size());
                    stream.next_in = in.data();
                    stream.avail_in = (unsigned int)file.gcount();
                    file_bytes_read += stream.avail_in;
                    if (stream.avail_in == 0) {
                        ok = false;
                        return false;
                    }
                }
                const int status = mz_inflate(&stream, MZ_NO_FLUSH);
                if (status == MZ_STREAM_END) {
                    ended = true;
                }
                else if (status != MZ_OK) {
                    ok = false;
                    return false;
                }
            }
            return true;
        }

        template <typename T>
        bool read_value(T& value) {
            return read(&value, sizeof(value));
        }

        bool failed() const {
            return !ok;
        }

        // How much of the (compressed) file has been read, for the progress.
        uint64_t bytes_read() const {
            return file_bytes_read;
        }

    private:
        uint64_t file_bytes_read = 0;
        std::ifstream file;
        std::vector<uint8_t> in;
        mz_stream stream;
        bool ok = false;
        bool initialized = false;
        bool ended = false;
    };


    // What the player chose for a pack (the prompts below).
    struct Options {
        int scale = 1;      // 1 (no upscale), 2 or 4
        bool rtz = false;   // a .rtz file instead of a pack folder
    };

    std::vector<uint8_t> encode_png(uint32_t width, uint32_t height, const uint8_t* rgba) {
        const size_t stride = size_t(width) * 4;
        std::vector<uint8_t> raw;
        raw.reserve((stride + 1) * height);
        for (uint32_t y = 0; y < height; y++) {
            raw.push_back(0);
            raw.insert(raw.end(), rgba + y * stride, rgba + (y + 1) * stride);
        }
        mz_ulong compressed_size = mz_compressBound((mz_ulong)raw.size());
        std::vector<uint8_t> compressed(compressed_size);
        if (mz_compress2(compressed.data(), &compressed_size, raw.data(), (mz_ulong)raw.size(), MZ_BEST_SPEED) != MZ_OK) {
            return {};
        }
        compressed.resize(compressed_size);

        std::vector<uint8_t> png = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        auto put_u32 = [&](uint32_t value) {
            png.push_back(uint8_t(value >> 24));
            png.push_back(uint8_t(value >> 16));
            png.push_back(uint8_t(value >> 8));
            png.push_back(uint8_t(value));
        };
        auto put_chunk = [&](const char* tag, const std::vector<uint8_t>& body) {
            put_u32((uint32_t)body.size());
            std::vector<uint8_t> tagged(tag, tag + 4);
            tagged.insert(tagged.end(), body.begin(), body.end());
            png.insert(png.end(), tagged.begin(), tagged.end());
            put_u32((uint32_t)mz_crc32(MZ_CRC32_INIT, tagged.data(), tagged.size()));
        };
        std::vector<uint8_t> header = {
            uint8_t(width >> 24), uint8_t(width >> 16), uint8_t(width >> 8), uint8_t(width),
            uint8_t(height >> 24), uint8_t(height >> 16), uint8_t(height >> 8), uint8_t(height),
            8, 6, 0, 0, 0, // 8-bit RGBA
        };
        put_chunk("IHDR", header);
        put_chunk("IDAT", compressed);
        put_chunk("IEND", {});
        return png;
    }

    std::string utf8(const std::filesystem::path& path) {
        const std::u8string text = path.u8string();
        return std::string(text.begin(), text.end());
    }

    // A mod id from a file name: letters, digits and underscores.
    std::string mod_id_from(const std::string& name) {
        std::string id;
        for (char c : name) {
            id += (std::isalnum((unsigned char)c) != 0) ? c : '_';
        }
        return id;
    }

    nlohmann::json source_of(const std::filesystem::path& htc) {
        std::error_code ec;
        return {
            { "file", utf8(htc.filename()) },
            { "size", std::filesystem::file_size(htc, ec) },
            { "modified", (long long)std::filesystem::last_write_time(htc, ec).time_since_epoch().count() },
        };
    }

    // ---- where the converted textures go --------------------------------------------------------------

    class Sink {
    public:
        virtual ~Sink() = default;
        // Called from several threads.
        virtual bool add(const std::string& name, const std::vector<uint8_t>& data) = 0;
    };

    // A pack folder: one file per texture.
    class FolderSink : public Sink {
    public:
        explicit FolderSink(std::filesystem::path folder) : folder(std::move(folder)) {}
        bool add(const std::string& name, const std::vector<uint8_t>& data) override {
            std::ofstream file(folder / std::filesystem::u8path(name), std::ios::binary);
            file.write(reinterpret_cast<const char*>(data.data()), (std::streamsize)data.size());
            return file.good();
        }
    private:
        std::filesystem::path folder;
    };

    // A .rtz: a zip with its files stored, not compressed (PNGs are already). ZIP64 records are written when
    // the archive passes 4 GB or 65535 files, as a 4x pack does.
    class ZipSink : public Sink {
    public:
        explicit ZipSink(const std::filesystem::path& path) : file(path, std::ios::binary | std::ios::trunc) {}

        bool add(const std::string& name, const std::vector<uint8_t>& data) override {
            std::lock_guard lock(mutex);
            if (!file.good()) {
                return false;
            }
            Entry entry;
            entry.name = name;
            entry.crc = (uint32_t)mz_crc32(MZ_CRC32_INIT, data.data(), data.size());
            entry.size = data.size();
            entry.offset = position;
            put_u32(0x04034B50);
            put_u16(entry.size >= 0xFFFFFFFFull ? 45 : 20);
            put_u16(0x0800); // UTF-8 names
            put_u16(0);      // stored
            put_u16(0);      // time
            put_u16(0x0021); // date: 1980-01-01
            put_u32(entry.crc);
            put_u32((uint32_t)std::min<uint64_t>(entry.size, 0xFFFFFFFFull));
            put_u32((uint32_t)std::min<uint64_t>(entry.size, 0xFFFFFFFFull));
            put_u16((uint16_t)name.size());
            put_u16(0);
            put(name.data(), name.size());
            put(data.data(), data.size());
            entries.push_back(std::move(entry));
            return file.good();
        }

        // Writes the central directory and closes the file.
        bool finish() {
            std::lock_guard lock(mutex);
            const uint64_t directory_offset = position;
            for (const Entry& entry : entries) {
                const bool far_offset = entry.offset >= 0xFFFFFFFFull;
                put_u32(0x02014B50);
                put_u16(45);
                put_u16(far_offset || entry.size >= 0xFFFFFFFFull ? 45 : 20);
                put_u16(0x0800);
                put_u16(0);
                put_u16(0);
                put_u16(0x0021);
                put_u32(entry.crc);
                put_u32((uint32_t)std::min<uint64_t>(entry.size, 0xFFFFFFFFull));
                put_u32((uint32_t)std::min<uint64_t>(entry.size, 0xFFFFFFFFull));
                put_u16((uint16_t)entry.name.size());
                put_u16(far_offset ? 12 : 0);
                put_u16(0); // comment
                put_u16(0); // disk
                put_u16(0); // internal attributes
                put_u32(0); // external attributes
                put_u32(far_offset ? 0xFFFFFFFFu : (uint32_t)entry.offset);
                put(entry.name.data(), entry.name.size());
                if (far_offset) {
                    put_u16(0x0001);
                    put_u16(8);
                    put_u64(entry.offset);
                }
            }
            const uint64_t directory_size = position - directory_offset;
            const bool zip64 = entries.size() >= 0xFFFF || directory_offset >= 0xFFFFFFFFull || directory_size >= 0xFFFFFFFFull;
            if (zip64) {
                const uint64_t record_offset = position;
                put_u32(0x06064B50);
                put_u64(44);
                put_u16(45);
                put_u16(45);
                put_u32(0);
                put_u32(0);
                put_u64(entries.size());
                put_u64(entries.size());
                put_u64(directory_size);
                put_u64(directory_offset);
                put_u32(0x07064B50);
                put_u32(0);
                put_u64(record_offset);
                put_u32(1);
            }
            put_u32(0x06054B50);
            put_u16(0);
            put_u16(0);
            put_u16((uint16_t)std::min<size_t>(entries.size(), 0xFFFF));
            put_u16((uint16_t)std::min<size_t>(entries.size(), 0xFFFF));
            put_u32((uint32_t)std::min<uint64_t>(directory_size, 0xFFFFFFFFull));
            put_u32((uint32_t)std::min<uint64_t>(directory_offset, 0xFFFFFFFFull));
            put_u16(0);
            file.flush();
            const bool ok = file.good();
            file.close();
            return ok;
        }

    private:
        struct Entry {
            std::string name;
            uint32_t crc = 0;
            uint64_t size = 0, offset = 0;
        };
        void put(const void* data, size_t size) {
            file.write(static_cast<const char*>(data), (std::streamsize)size);
            position += size;
        }
        void put_u16(uint16_t v) {
            const uint8_t b[2] = { uint8_t(v), uint8_t(v >> 8) };
            put(b, 2);
        }
        void put_u32(uint32_t v) {
            const uint8_t b[4] = { uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24) };
            put(b, 4);
        }
        void put_u64(uint64_t v) {
            put_u32((uint32_t)v);
            put_u32((uint32_t)(v >> 32));
        }
        std::ofstream file;
        std::mutex mutex;
        std::vector<Entry> entries;
        uint64_t position = 0;
    };

    // ---- decoding a texture to RGBA8 ------------------------------------------------------------------

    // A texture's header, after its checksum: the same in both formats.
    struct TextureHeader {
        uint32_t width = 0, height = 0, gl_format = 0, data_size = 0;
        uint16_t texture_format = 0, pixel_type = 0, formatsize = 0;
        uint8_t is_hires = 0;
    };

    void rgb565(uint32_t v, int& r, int& g, int& b) {
        r = int((v >> 11) & 31) * 255 / 31;
        g = int((v >> 5) & 63) * 255 / 63;
        b = int(v & 31) * 255 / 31;
    }

    // DXT1 (0x83F0 RGB, 0x83F1 RGBA), DXT3 (0x83F2) and DXT5 (0x83F3).
    bool decode_s3tc(const std::vector<uint8_t>& data, uint32_t width, uint32_t height, uint32_t format, std::vector<uint8_t>& rgba) {
        const uint32_t block_columns = (width + 3) / 4, block_rows = (height + 3) / 4;
        const bool dxt1 = format == 0x83F0 || format == 0x83F1;
        const size_t block_size = dxt1 ? 8 : 16;
        if (data.size() < size_t(block_columns) * block_rows * block_size) {
            return false;
        }
        rgba.assign(size_t(width) * height * 4, 0);
        for (uint32_t by = 0; by < block_rows; by++) {
            for (uint32_t bx = 0; bx < block_columns; bx++) {
                const uint8_t* block = data.data() + (size_t(by) * block_columns + bx) * block_size;
                const uint8_t* colors = dxt1 ? block : block + 8;
                int alpha[16];
                if (format == 0x83F2) {
                    for (int i = 0; i < 16; i++) {
                        alpha[i] = ((block[i / 2] >> ((i & 1) * 4)) & 15) * 17;
                    }
                }
                else if (format == 0x83F3) {
                    int palette[8] = { block[0], block[1] };
                    if (palette[0] > palette[1]) {
                        for (int i = 1; i < 7; i++) {
                            palette[i + 1] = ((7 - i) * palette[0] + i * palette[1]) / 7;
                        }
                    }
                    else {
                        for (int i = 1; i < 5; i++) {
                            palette[i + 1] = ((5 - i) * palette[0] + i * palette[1]) / 5;
                        }
                        palette[6] = 0;
                        palette[7] = 255;
                    }
                    uint64_t bits = 0;
                    for (int i = 0; i < 6; i++) {
                        bits |= uint64_t(block[2 + i]) << (8 * i);
                    }
                    for (int i = 0; i < 16; i++) {
                        alpha[i] = palette[(bits >> (3 * i)) & 7];
                    }
                }
                const uint32_t c0 = colors[0] | (colors[1] << 8), c1 = colors[2] | (colors[3] << 8);
                int r[4], g[4], b[4], a[4] = { 255, 255, 255, 255 };
                rgb565(c0, r[0], g[0], b[0]);
                rgb565(c1, r[1], g[1], b[1]);
                if (c0 > c1 || !dxt1) {
                    r[2] = (2 * r[0] + r[1]) / 3; g[2] = (2 * g[0] + g[1]) / 3; b[2] = (2 * b[0] + b[1]) / 3;
                    r[3] = (r[0] + 2 * r[1]) / 3; g[3] = (g[0] + 2 * g[1]) / 3; b[3] = (b[0] + 2 * b[1]) / 3;
                }
                else {
                    r[2] = (r[0] + r[1]) / 2; g[2] = (g[0] + g[1]) / 2; b[2] = (b[0] + b[1]) / 2;
                    r[3] = g[3] = b[3] = 0;
                    if (format == 0x83F1) {
                        a[3] = 0;
                    }
                }
                const uint32_t indices = colors[4] | (colors[5] << 8) | (colors[6] << 16) | (uint32_t(colors[7]) << 24);
                for (int i = 0; i < 16; i++) {
                    const uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x >= width || y >= height) {
                        continue;
                    }
                    const int c = int((indices >> (2 * i)) & 3);
                    uint8_t* out = rgba.data() + (size_t(y) * width + x) * 4;
                    out[0] = uint8_t(r[c]);
                    out[1] = uint8_t(g[c]);
                    out[2] = uint8_t(b[c]);
                    out[3] = uint8_t(format == 0x83F2 || format == 0x83F3 ? alpha[i] : a[c]);
                }
            }
        }
        return true;
    }

    // The texture's pixels as RGBA8: RGBA8 and RGB8, 16-bit 4444, 5551 and 565, and S3TC, zlib-compressed or
    // not. False for any other.
    bool decode_texture(const TextureHeader& header, const std::vector<uint8_t>& stored, std::vector<uint8_t>& rgba) {
        const uint32_t width = header.width, height = header.height;
        if (width == 0 || height == 0 || width > 8192 || height > 8192) {
            return false;
        }
        const uint32_t format = header.gl_format & ~gl_texfmt_gz;
        const bool s3tc = format >= 0x83F0 && format <= 0x83F3;
        const size_t pixels = size_t(width) * height;

        const std::vector<uint8_t>* source = &stored;
        std::vector<uint8_t> inflated;
        if (header.gl_format & gl_texfmt_gz) {
            const size_t capacity = s3tc ? size_t((width + 3) / 4) * ((height + 3) / 4) * 16 : pixels * 4;
            inflated.resize(capacity);
            mz_ulong length = (mz_ulong)inflated.size();
            if (mz_uncompress(inflated.data(), &length, stored.data(), (mz_ulong)stored.size()) != MZ_OK) {
                return false;
            }
            inflated.resize(length);
            source = &inflated;
        }
        const std::vector<uint8_t>& data = *source;

        if (s3tc) {
            return decode_s3tc(data, width, height, format, rgba);
        }
        if (header.pixel_type == gl_unsigned_byte) {
            if (data.size() == pixels * 4) {
                rgba = data;
                return true;
            }
            if (data.size() == pixels * 3) {
                rgba.resize(pixels * 4);
                for (size_t i = 0; i < pixels; i++) {
                    rgba[i * 4] = data[i * 3];
                    rgba[i * 4 + 1] = data[i * 3 + 1];
                    rgba[i * 4 + 2] = data[i * 3 + 2];
                    rgba[i * 4 + 3] = 255;
                }
                return true;
            }
            return false;
        }
        if (data.size() == pixels * 2 && (header.pixel_type == 0x8033 || header.pixel_type == 0x8034 || header.pixel_type == 0x8363)) {
            rgba.resize(pixels * 4);
            for (size_t i = 0; i < pixels; i++) {
                const uint32_t v = data[i * 2] | (data[i * 2 + 1] << 8);
                int r, g, b, a;
                if (header.pixel_type == 0x8033) { // 4444
                    r = int((v >> 12) & 15) * 17; g = int((v >> 8) & 15) * 17; b = int((v >> 4) & 15) * 17; a = int(v & 15) * 17;
                }
                else if (header.pixel_type == 0x8034) { // 5551
                    r = int((v >> 11) & 31) * 255 / 31; g = int((v >> 6) & 31) * 255 / 31; b = int((v >> 1) & 31) * 255 / 31;
                    a = (v & 1) * 255;
                }
                else { // 565
                    rgb565(v, r, g, b);
                    a = 255;
                }
                rgba[i * 4] = uint8_t(r);
                rgba[i * 4 + 1] = uint8_t(g);
                rgba[i * 4 + 2] = uint8_t(b);
                rgba[i * 4 + 3] = uint8_t(a);
            }
            return true;
        }
        return false;
    }

    // ---- upscaling: Catmull-Rom bicubic, separable, on premultiplied alpha ----------------------------

    float cubic_weight(float t) {
        t = std::fabs(t);
        if (t < 1.0f) {
            return 1.5f * t * t * t - 2.5f * t * t + 1.0f;
        }
        if (t < 2.0f) {
            return -0.5f * t * t * t + 2.5f * t * t - 4.0f * t + 2.0f;
        }
        return 0.0f;
    }

    // Per output pixel: the first of its four source pixels and their weights.
    void cubic_weights(uint32_t out_size, int scale, std::vector<int>& first, std::vector<float>& weights) {
        first.resize(out_size);
        weights.resize(size_t(out_size) * 4);
        for (uint32_t o = 0; o < out_size; o++) {
            const float source = (o + 0.5f) / scale - 0.5f;
            const int f = int(std::floor(source)) - 1;
            first[o] = f;
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) {
                weights[size_t(o) * 4 + k] = cubic_weight(source - float(f + k));
                sum += weights[size_t(o) * 4 + k];
            }
            for (int k = 0; k < 4; k++) {
                weights[size_t(o) * 4 + k] /= sum;
            }
        }
    }

    std::vector<uint8_t> upscale(const std::vector<uint8_t>& rgba, uint32_t width, uint32_t height, int scale) {
        const uint32_t out_width = width * scale, out_height = height * scale;
        std::vector<int> first_x, first_y;
        std::vector<float> weights_x, weights_y;
        cubic_weights(out_width, scale, first_x, weights_x);
        cubic_weights(out_height, scale, first_y, weights_y);

        std::vector<float> source(size_t(width) * height * 4);
        for (size_t i = 0; i < size_t(width) * height; i++) {
            const float a = rgba[i * 4 + 3] / 255.0f;
            source[i * 4] = rgba[i * 4] * a;
            source[i * 4 + 1] = rgba[i * 4 + 1] * a;
            source[i * 4 + 2] = rgba[i * 4 + 2] * a;
            source[i * 4 + 3] = rgba[i * 4 + 3];
        }
        std::vector<float> middle(size_t(out_width) * height * 4);
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < out_width; x++) {
                float sum[4] = {};
                for (int k = 0; k < 4; k++) {
                    const int sx = std::clamp(first_x[x] + k, 0, int(width) - 1);
                    const float weight = weights_x[size_t(x) * 4 + k];
                    const float* s = &source[(size_t(y) * width + sx) * 4];
                    for (int c = 0; c < 4; c++) {
                        sum[c] += s[c] * weight;
                    }
                }
                std::memcpy(&middle[(size_t(y) * out_width + x) * 4], sum, sizeof(sum));
            }
        }
        std::vector<uint8_t> out(size_t(out_width) * out_height * 4);
        for (uint32_t y = 0; y < out_height; y++) {
            for (uint32_t x = 0; x < out_width; x++) {
                float sum[4] = {};
                for (int k = 0; k < 4; k++) {
                    const int sy = std::clamp(first_y[y] + k, 0, int(height) - 1);
                    const float weight = weights_y[size_t(y) * 4 + k];
                    const float* m = &middle[(size_t(sy) * out_width + x) * 4];
                    for (int c = 0; c < 4; c++) {
                        sum[c] += m[c] * weight;
                    }
                }
                const float a = std::clamp(sum[3], 0.0f, 255.0f);
                const float inverse = a > 0.5f ? 255.0f / a : 0.0f;
                uint8_t* o = &out[(size_t(y) * out_width + x) * 4];
                for (int c = 0; c < 3; c++) {
                    o[c] = uint8_t(std::clamp(sum[c] * inverse, 0.0f, 255.0f) + 0.5f);
                }
                o[3] = uint8_t(a + 0.5f);
            }
        }
        return out;
    }

    // ---- the conversion: textures in, PNGs out, on a few threads --------------------------------------

    // Textures are handed to it one at a time as the pack is read; worker threads upscale them (if asked),
    // encode the PNG and give it to the sink. submit() waits when the workers are behind, so the memory
    // held stays small.
    class Converter {
    public:
        Converter(Sink& sink, int scale) : sink(sink), scale(scale) {
            const unsigned cores = std::max(std::thread::hardware_concurrency(), 2u);
            const unsigned count = std::min(cores - 1, 8u);
            capacity = count * 2;
            for (unsigned i = 0; i < count; i++) {
                workers.emplace_back([this] { work(); });
            }
        }

        ~Converter() {
            finish();
        }

        // The same picture under each of the names (several when an old pack's format has to be guessed).
        void submit(std::vector<std::string> names, uint32_t width, uint32_t height, std::vector<uint8_t>&& rgba) {
            std::unique_lock lock(mutex);
            std::vector<std::string> fresh;
            for (std::string& name : names) {
                if (seen.insert(name).second) { // a name already used: the first one is kept
                    fresh.push_back(std::move(name));
                }
            }
            if (fresh.empty()) {
                return;
            }
            space.wait(lock, [this] { return jobs.size() < capacity; });
            jobs.push_back({ std::move(fresh), width, height, std::move(rgba) });
            ready.notify_one();
        }

        void finish() {
            {
                std::lock_guard lock(mutex);
                if (done) {
                    return;
                }
                done = true;
            }
            ready.notify_all();
            for (std::thread& worker : workers) {
                worker.join();
            }
        }

        size_t written() const {
            return written_count.load();
        }

    private:
        struct Job {
            std::vector<std::string> names;
            uint32_t width, height;
            std::vector<uint8_t> rgba;
        };

        void work() {
            while (true) {
                Job job;
                {
                    std::unique_lock lock(mutex);
                    ready.wait(lock, [this] { return done || !jobs.empty(); });
                    if (jobs.empty()) {
                        return;
                    }
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
                space.notify_one();
                uint32_t width = job.width, height = job.height;
                if (scale > 1) {
                    job.rgba = upscale(job.rgba, width, height, scale);
                    width *= scale;
                    height *= scale;
                }
                const std::vector<uint8_t> png = encode_png(width, height, job.rgba.data());
                if (!png.empty()) {
                    bool all = true;
                    for (const std::string& name : job.names) {
                        all = sink.add(name, png) && all;
                    }
                    if (all) {
                        written_count++;
                    }
                }
            }
        }

        Sink& sink;
        const int scale;
        size_t capacity = 2;
        std::vector<std::thread> workers;
        std::mutex mutex;
        std::condition_variable ready, space;
        std::deque<Job> jobs;
        std::set<std::string> seen;
        bool done = false;
        std::atomic<size_t> written_count = 0;
    };

    // One texture of a pack, decoded and given to the converter under its Rice name. False if it's skipped
    // (a format this can't read, or its data isn't what its header says).
    bool queue_texture(Converter& converter, uint64_t checksum, const TextureHeader& header, const std::vector<uint8_t>& data, bool has_format) {
        std::vector<uint8_t> rgba;
        if (!decode_texture(header, data, rgba)) {
            return false;
        }
        const uint32_t crc = uint32_t(checksum), palette = uint32_t(checksum >> 32);
        auto name_for = [&](int format, int size) {
            char name[128];
            if (palette != 0) {
                std::snprintf(name, sizeof(name), "%s#%08X#%d#%d#%08X_all.png", rom_name, crc, format, size, palette);
            }
            else {
                std::snprintf(name, sizeof(name), "%s#%08X#%d#%d_all.png", rom_name, crc, format, size);
            }
            return std::string(name);
        };
        std::vector<std::string> names;
        if (has_format) {
            names.push_back(name_for(header.formatsize & 0xFF, header.formatsize >> 8));
        }
        else {
            // An older cache doesn't record the N64 format and size, which are part of the name: the
            // picture is written under each one it could have (RT64 uses the one that matches).
            static const int plain[][2] = { { 0, 2 }, { 0, 3 }, { 3, 0 }, { 3, 1 }, { 3, 2 }, { 4, 0 }, { 4, 1 } };
            static const int paletted[][2] = { { 2, 0 }, { 2, 1 } };
            if (palette != 0) {
                for (const auto& fs : paletted) {
                    names.push_back(name_for(fs[0], fs[1]));
                }
            }
            else {
                for (const auto& fs : plain) {
                    names.push_back(name_for(fs[0], fs[1]));
                }
            }
        }
        converter.submit(std::move(names), header.width, header.height, std::move(rgba));
        return true;
    }

    template <typename Reader>
    bool read_texture_header(Reader& reader, TextureHeader& header, bool has_format) {
        if (!(reader.read_value(header.width) && reader.read_value(header.height) && reader.read_value(header.gl_format) &&
            reader.read_value(header.texture_format) && reader.read_value(header.pixel_type) && reader.read_value(header.is_hires))) {
            return false;
        }
        header.formatsize = 0;
        return (!has_format || reader.read_value(header.formatsize)) && reader.read_value(header.data_size);
    }

    // A plain file, read as the gzip reader is, for the .hts.
    class FileReader {
    public:
        explicit FileReader(const std::filesystem::path& path) : file(path, std::ios::binary) {}
        bool read(void* destination, size_t size) {
            return bool(file.read(static_cast<char*>(destination), (std::streamsize)size));
        }
        template <typename T>
        bool read_value(T& value) {
            return read(&value, sizeof(value));
        }
        bool seek(uint64_t offset) {
            file.clear();
            return bool(file.seekg((std::streamoff)offset, std::ios::beg));
        }
    private:
        std::ifstream file;
    };

    // The textures of a .htc, one after another in its gzip stream. False if it isn't one this can read.
    bool unpack_htc(const std::filesystem::path& htc, Converter& converter, const std::function<void(int)>& progress,
        size_t& written, size_t& skipped) {
        std::error_code ec;
        const uint64_t total = std::max<uint64_t>(std::filesystem::file_size(htc, ec), 1);
        GzipReader reader(htc);
        int32_t version = 0, config = 0;
        // The new format starts with its version; an older cache starts with its config instead.
        if (!reader.read_value(version)) {
            return false;
        }
        const bool has_format = version == htc_version;
        if (has_format && !reader.read_value(config)) {
            return false;
        }
        std::vector<uint8_t> data;
        while (true) {
            progress(int(std::min<uint64_t>(reader.bytes_read() * 100 / total, 100)));
            uint64_t checksum = 0;
            TextureHeader header;
            if (!reader.read_value(checksum) || !read_texture_header(reader, header, has_format)) {
                break;
            }
            data.resize(header.data_size);
            if (!reader.read(data.data(), data.size())) {
                break;
            }
            if (queue_texture(converter, checksum, header, data, has_format)) {
                written++;
            }
            else {
                skipped++;
            }
        }
        if (reader.failed()) {
            std::fprintf(stderr, "[texture packs] %s: the file ends early or is damaged; unpacked what was readable\n",
                utf8(htc.filename()).c_str());
        }
        return true;
    }

    // The textures of a .hts, found through its index. False if it isn't one this can read.
    bool unpack_hts(const std::filesystem::path& hts, Converter& converter, const std::function<void(int)>& progress,
        size_t& written, size_t& skipped) {
        std::error_code ec;
        const uint64_t file_size = std::filesystem::file_size(hts, ec);
        FileReader reader(hts);
        int32_t version = 0, config = 0;
        int64_t index_offset = 0;
        if (!reader.read_value(version)) {
            return false;
        }
        const bool has_format = version == htc_version;
        if ((has_format && !reader.read_value(config)) || !reader.read_value(index_offset) || index_offset <= 0 || (uint64_t)index_offset >= file_size || !reader.seek((uint64_t)index_offset)) {
            return false;
        }
        int32_t count = 0;
        if (!reader.read_value(count) || count <= 0 || (uint64_t)count > (file_size - (uint64_t)index_offset) / 16) {
            return false;
        }
        std::vector<std::pair<uint64_t, uint64_t>> entries; // checksum, offset
        entries.reserve((size_t)count);
        for (int32_t i = 0; i < count; i++) {
            uint64_t checksum = 0;
            int64_t value = 0;
            if (!reader.read_value(checksum) || !reader.read_value(value)) {
                return false;
            }
            entries.push_back({ checksum, (uint64_t)value & 0xFFFFFFFFFFFFull });
        }
        // In the file's order, so it's read front to back.
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.second < b.second; });

        std::vector<uint8_t> data;
        for (size_t i = 0; i < entries.size(); i++) {
            progress(int(i * 100 / entries.size()));
            const uint64_t checksum = entries[i].first, offset = entries[i].second;
            TextureHeader header;
            if (offset >= file_size || !reader.seek(offset) || !read_texture_header(reader, header, has_format) ||
                header.data_size > file_size - offset) {
                skipped++;
                continue;
            }
            data.resize(header.data_size);
            if (!reader.read(data.data(), data.size())) {
                skipped++;
                continue;
            }
            if (queue_texture(converter, checksum, header, data, has_format)) {
                written++;
            }
            else {
                skipped++;
            }
        }
        return true;
    }

    std::vector<uint8_t> text_bytes(const std::string& text) {
        return std::vector<uint8_t>(text.begin(), text.end());
    }

    // Converts a pack as the player chose: into a pack folder beside it (the .htc's name without the
    // extension), or into a .rtz there. progress is given the share of the pack read so far, in percent.
    bool unpack(const std::filesystem::path& htc, const Options& options, const std::function<void(int)>& progress) {
        const std::filesystem::path mods = htc.parent_path();
        const std::string stem = utf8(htc.stem());
        const std::filesystem::path folder = mods / htc.stem();
        const std::filesystem::path rtz = mods / (utf8(htc.stem()) + ".rtz");
        const std::filesystem::path rtz_part = mods / (utf8(htc.stem()) + ".rtz.part");
        std::error_code ec;

        std::unique_ptr<Sink> sink;
        ZipSink* zip = nullptr;
        if (options.rtz) {
            // An earlier folder of ours (marked by its source record) would have the same mod id.
            if (std::filesystem::exists(folder / source_record, ec)) {
                std::filesystem::remove_all(folder, ec);
            }
            auto made = std::make_unique<ZipSink>(rtz_part);
            zip = made.get();
            sink = std::move(made);
        }
        else {
            std::filesystem::create_directories(folder, ec);
            for (const auto& entry : std::filesystem::directory_iterator{ folder, ec }) {
                if (entry.path().extension() == ".png") {
                    std::filesystem::remove(entry.path(), ec);
                }
            }
            sink = std::make_unique<FolderSink>(folder);
        }

        size_t written = 0, skipped = 0;
        bool readable;
        {
            Converter converter(*sink, options.scale);
            readable = htc.extension() == ".hts" ? unpack_hts(htc, converter, progress, written, skipped)
                                                  : unpack_htc(htc, converter, progress, written, skipped);
            converter.finish();
        }
        if (!readable) {
            std::fprintf(stderr, "[texture packs] %s: not a GLideN64 texture pack this can convert (not a .htc or .hts)\\n",
                utf8(htc.filename()).c_str());
            if (zip != nullptr) {
                zip->finish();
                std::filesystem::remove(rtz_part, ec);
            }
            return false;
        }

        const nlohmann::json database = {
            { "configuration", { { "autoPath", "rice" }, { "configurationVersion", 3 }, { "hashVersion", 5 } } },
            { "textures", nlohmann::json::array() },
        };
        sink->add("rt64.json", text_bytes(database.dump(4)));
        if (zip != nullptr) {
            const bool closed = zip->finish();
            if (!closed || written == 0) {
                std::filesystem::remove(rtz_part, ec);
                return false;
            }
            std::filesystem::remove(rtz, ec);
            std::filesystem::rename(rtz_part, rtz, ec);
            if (ec) {
                std::filesystem::remove(rtz_part, ec);
                return false;
            }
        }
        else {
            const nlohmann::json manifest = {
                { "game_id", "conker" },
                { "id", mod_id_from(stem) },
                { "version", "1.0.0" },
                { "display_name", stem },
                { "description", "Converted from the GLideN64 texture pack " + utf8(htc.filename()) + "." },
                { "short_description", "GLideN64 texture pack" },
                { "authors", { "Unknown" } },
                { "minimum_recomp_version", "0.1.0" },
            };
            sink->add("mod.json", text_bytes(manifest.dump(4)));
            sink->add(source_record, text_bytes(source_of(htc).dump(4)));
        }
        std::printf("[texture packs] %s: %zu textures converted%s\n", utf8(htc.filename()).c_str(), written,
            skipped != 0 ? (", " + std::to_string(skipped) + " skipped (a format this can't read)").c_str() : "");
        return written != 0;
    }
}

namespace {
    // The question the player is asked about each new pack, a prompt at a time (recompui's prompts have two
    // buttons, so "No upscale / 2x / 4x" is two of them). All of this is used on the main thread, from
    // update_unpacking, as recompui's prompts are (as its mod installer does), not while the UI thread
    // may be building a menu; the buttons only set `answer`.
    enum class Stage { Idle, AskConvert, AskUpscale, AskAmount, AskOutput, Converting };
    Stage stage = Stage::Idle;
    std::atomic<bool> scan_requested = false;
    std::atomic<int> answer = -1; // 1 for the first button, 0 for the second
    bool prompt_shown = false;
    std::vector<std::filesystem::path> queue; // the packs still to ask about, the one being asked first
    Options options;
    std::vector<std::string> errors;
    // .htc files that couldn't be converted this session, not asked about again until the next start.
    std::vector<std::filesystem::path> failed;
    int shown_percent = -1;

    // What the converting thread tells the main thread, which shows it.
    struct Status {
        std::string file;
        int percent = -1;
        bool finished = false;
        bool ok = false;
    };
    std::mutex status_mutex;
    Status status;

    std::filesystem::path choices_path() {
        return recomp::mods::get_mods_directory() / "gliden64_packs.json";
    }

    nlohmann::json read_choices() {
        std::ifstream file(choices_path());
        nlohmann::json choices = nlohmann::json::parse(file, nullptr, false);
        return choices.is_object() ? choices : nlohmann::json::object();
    }

    // Remembers what became of a pack (declined, or converted and how), against the file's size and time, so a
    // changed file is asked about again.
    void record(const std::filesystem::path& htc, const char* state, const Options& chosen) {
        nlohmann::json choices = read_choices();
        nlohmann::json entry = source_of(htc);
        entry["state"] = state;
        entry["output"] = chosen.rtz ? "rtz" : "folder";
        entry["scale"] = chosen.scale;
        choices[utf8(htc.filename())] = entry;
        std::ofstream(choices_path()) << choices.dump(4);
    }

    // The .htc and .hts files in the mods folder that haven't been dealt with: not converted yet or changed
    // since, and not declined.
    std::vector<std::filesystem::path> packs_to_ask() {
        std::vector<std::filesystem::path> found;
        const std::filesystem::path mods = recomp::mods::get_mods_directory();
        const nlohmann::json choices = read_choices();
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator{ mods, std::filesystem::directory_options::skip_permission_denied, ec }) {
            const std::filesystem::path& htc = entry.path();
            if (!entry.is_regular_file(ec) || (htc.extension() != ".htc" && htc.extension() != ".hts") ||
                std::find(failed.begin(), failed.end(), htc) != failed.end()) {
                continue;
            }
            const nlohmann::json source = source_of(htc);
            const std::filesystem::path folder = mods / htc.stem();

            // A folder unpacked by an earlier version of the game, or by this one.
            nlohmann::json folder_record;
            {
                std::ifstream record_file(folder / source_record);
                folder_record = nlohmann::json::parse(record_file, nullptr, false);
            }
            if (folder_record == source && std::filesystem::exists(folder / "rt64.json", ec)) {
                continue;
            }

            const auto choice = choices.find(utf8(htc.filename()));
            if (choice != choices.end() && choice->is_object() && choice->value("size", -1LL) == source["size"].get<long long>() &&
                choice->value("modified", 0LL) == source["modified"].get<long long>()) {
                const std::string state = choice->value("state", "");
                if (state == "declined") {
                    continue;
                }
                if (state == "converted") {
                    const bool exists = choice->value("output", "folder") == "rtz" ?
                        std::filesystem::exists(mods / (utf8(htc.stem()) + ".rtz"), ec) :
                        std::filesystem::exists(folder / "rt64.json", ec);
                    if (exists) {
                        continue;
                    }
                }
            }
            found.push_back(htc);
        }
        return found;
    }

    // On its own thread: converts the pack, telling the main thread the progress (update_unpacking).
    void convert_pack(std::filesystem::path htc, Options chosen) {
        const std::string file = utf8(htc.filename());
        std::printf("[texture packs] Converting the GLideN64 texture pack %s (%s%s)...\n", file.c_str(),
            chosen.scale > 1 ? (std::to_string(chosen.scale) + "x, ").c_str() : "no upscale, ", chosen.rtz ? ".rtz" : "pack folder");
        std::fflush(stdout);
        const bool converted = unpack(htc, chosen, [&](int percent) {
            std::lock_guard lock(status_mutex);
            status.file = file;
            status.percent = percent;
        });
        std::lock_guard lock(status_mutex);
        status.file = file;
        status.finished = true;
        status.ok = converted;
    }

    // Opens a two-button prompt whose buttons set `answer`. False while another prompt is still open.
    bool ask(const std::string& title, const std::string& text, const std::string& first, const std::string& second) {
        if (recompui::is_prompt_open()) {
            return false;
        }
        answer = -1;
        recompui::open_choice_prompt(title, text, first, second, [] { answer = 1; }, [] { answer = 0; },
            recompui::ButtonStyle::Success, recompui::ButtonStyle::Tertiary, false);
        prompt_shown = true;
        return true;
    }

    // To the next stage, which asks its question on the next update.
    void go(Stage next) {
        stage = next;
        prompt_shown = false;
        answer = -1;
    }

    // The pack in front of the queue is dealt with: the next one is asked about, or the session ends.
    void next_pack() {
        if (!queue.empty()) {
            queue.erase(queue.begin());
        }
        options = {};
        if (!queue.empty()) {
            go(Stage::AskConvert);
            return;
        }
        stage = Stage::Idle;
        prompt_shown = false;
        if (!errors.empty()) {
            std::string list;
            for (const std::string& file : errors) {
                list += (list.empty() ? "" : ", ") + file;
            }
            errors.clear();
            recompui::open_info_prompt("Texture Pack", list + " couldn't be converted: it isn't a GLideN64 texture "
                "cache (.htc) or storage (.hts), or it's damaged.", "OK", {}, recompui::ButtonStyle::Tertiary);
        }
    }
}

std::string conker::texture_packs::gliden64_pack_id(const std::filesystem::path& htc) {
    return mod_id_from(utf8(htc.stem()));
}

void conker::texture_packs::unpack_gliden64_packs() {
    scan_requested = true;
}

void conker::texture_packs::update_unpacking() {
    if (stage == Stage::Idle) {
        if (!scan_requested.exchange(false) || ultramodern::is_game_started()) {
            return;
        }
        queue = packs_to_ask();
        if (queue.empty()) {
            return;
        }
        options = {};
        go(Stage::AskConvert);
    }

    const std::filesystem::path pack = queue.empty() ? std::filesystem::path{} : queue.front();
    const std::string file = utf8(pack.filename());
    switch (stage) {
    case Stage::AskConvert:
        if (!prompt_shown) {
            ask("Texture Pack", file + " is a GLideN64 texture pack. Convert it for the game? It's converted once: "
                "a large pack takes a minute or so, and longer when upscaled.", "Yes", "No");
        }
        else if (answer >= 0) {
            if (answer == 1) {
                go(Stage::AskUpscale);
            }
            else {
                record(pack, "declined", options);
                next_pack();
            }
        }
        break;
    case Stage::AskUpscale:
        if (!prompt_shown) {
            ask("Upscale the textures?", "Larger textures look sharper, and take longer to convert and more disk space.",
                "No upscale", "Upscale...");
        }
        else if (answer >= 0) {
            if (answer == 1) {
                options.scale = 1;
                go(Stage::AskOutput);
            }
            else {
                go(Stage::AskAmount);
            }
        }
        break;
    case Stage::AskAmount:
        if (!prompt_shown) {
            ask("Upscale by how much?", "4x is large: a big pack can take hours and many GB.", "2x", "4x");
        }
        else if (answer >= 0) {
            options.scale = answer == 1 ? 2 : 4;
            go(Stage::AskOutput);
        }
        break;
    case Stage::AskOutput:
        if (!prompt_shown) {
            ask("Output?", "A texture pack folder is ready for the mods folder as it is; an RT64 texture pack file (.rtz) "
                "is one file to keep or share.", "Texture pack folder", "RT64 texture pack (.rtz)");
        }
        else if (answer >= 0) {
            options.rtz = answer != 1;
            {
                std::lock_guard lock(status_mutex);
                status = {};
            }
            shown_percent = -1;
            go(Stage::Converting);
            std::thread(convert_pack, pack, options).detach();
        }
        break;
    case Stage::Converting: {
        Status now;
        {
            std::lock_guard lock(status_mutex);
            if (status.file.empty() && !status.finished) {
                return;
            }
            now = status;
        }
        if (!now.finished) {
            if (now.percent != shown_percent && !recompui::is_prompt_open()) {
                shown_percent = now.percent;
                recompui::open_notification("Converting a Texture Pack",
                    now.file + ": " + std::to_string(now.percent) + "%. A GLideN64 texture pack is converted once; "
                    "a large one takes a minute or so, and longer when upscaled.");
            }
            return;
        }
        if (shown_percent != -1) {
            recompui::close_prompt();
            shown_percent = -1;
        }
        if (now.ok) {
            record(pack, "converted", options);
        }
        else {
            failed.push_back(pack);
            errors.push_back(file);
        }
        // Has the runtime open the packs (turning a new one on, as any new mod) and applies the Texture Packs
        // setting again. The mods can't change once the game has started (they're opened at the next start).
        if (!ultramodern::is_game_started()) {
            recomp::mods::scan_mods();
            conker::texture_packs::apply();
            recompui::update_mod_list(false);
        }
        next_pack();
        break;
    }
    default:
        break;
    }
}
