#include "core/scale_constants.hh"
// package_native.cpp — pack, verify, and load a native artifact.
// Decompression uses the host libzstd via dlopen. The signature check is
// ed25519 over the archive's raw SHA-256. Official aura- names need a key
// listed in the index config. An unsigned community archive needs
// [allow-native]. A local build recorded in aura.lock.local skips that gate.

#include "compiler/package_native.hh"

#include "cli/package_index.hh"
#include "compiler/package_fetch_guard.hh"
#include "compiler/ed25519_verify.hh"
#include "compiler/package_tree.hh"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aura::pkg {
namespace {

    namespace fs = std::filesystem;

    constexpr int kExtAbi = 1;
    constexpr int kValueAbi = 4;
    constexpr std::size_t kMaxArchive = 32U * 1024U * 1024U;

    std::string trim_copy(std::string_view text) {
        auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
        std::size_t begin = 0;
        while (begin < text.size() && space(text[begin]))
            ++begin;
        std::size_t end = text.size();
        while (end > begin && space(text[end - 1]))
            --end;
        return std::string(text.substr(begin, end - begin));
    }

    int hex_value(char c) {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    }

    bool decode_hex(std::string_view text, std::size_t bytes, std::uint8_t* out) {
        if (text.size() != bytes * 2)
            return false;
        for (std::size_t index = 0; index < bytes; ++index) {
            const int hi = hex_value(text[index * 2]);
            const int lo = hex_value(text[index * 2 + 1]);
            if (hi < 0 || lo < 0)
                return false;
            out[index] = static_cast<std::uint8_t>((hi << 4) | lo);
        }
        return true;
    }

    bool decode_prefixed(std::string_view text, std::string_view prefix, std::size_t bytes,
                         std::uint8_t* out) {
        if (!text.starts_with(prefix))
            return false;
        return decode_hex(text.substr(prefix.size()), bytes, out);
    }

    bool read_file(const fs::path& path, std::string& out, std::string& error) {
        return read_binary(path, out, error);
    }

    bool write_atomic(const fs::path& path, std::string_view bytes, std::string& error) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        const fs::path tmp = path.string() + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                error = std::format("error: cannot write {}", path.string());
                return false;
            }
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            out.close();
            if (!out) {
                error = std::format("error: cannot write {}", path.string());
                return false;
            }
        }
        fs::rename(tmp, path, ec);
        if (ec) {
            error = std::format("error: cannot replace {}", path.string());
            return false;
        }
        return true;
    }

    std::string file_url(const fs::path& path) {
        std::error_code ec;
        const fs::path absolute = fs::absolute(path, ec);
        const fs::path chosen = ec ? path : absolute;
        return "file://" + chosen.generic_string();
    }

    bool package_token(const std::string& name) {
        if (name.empty())
            return false;
        for (std::size_t index = 0; index < name.size(); ++index) {
            const unsigned char c = static_cast<unsigned char>(name[index]);
            const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
            if (!ok)
                return false;
            if (c == '-' && (index == 0 || index + 1 == name.size() || name[index - 1] == '-'))
                return false;
        }
        return name != "aura";
    }

    bool exact_version(const std::string& text) {
        int dots = 0;
        int run = 0;
        for (const char c : text) {
            if (c == '.') {
                if (run == 0)
                    return false;
                ++dots;
                run = 0;
                continue;
            }
            if (c < '0' || c > '9')
                return false;
            ++run;
        }
        return dots == 2 && run > 0;
    }

    std::string underscore_name(std::string name) {
        for (char& c : name) {
            if (c == '-')
                c = '_';
        }
        return name;
    }

    template <typename Fn> Fn load_symbol(void* handle, const char* name) {
        static_assert(sizeof(Fn) == sizeof(void*));
        void* symbol = ::dlsym(handle, name);
        Fn fn = nullptr;
        if (symbol != nullptr)
            std::memcpy(&fn, &symbol, sizeof(fn));
        return fn;
    }

    struct ZstdApi {
        void* handle = nullptr;
        std::size_t (*compress)(void*, std::size_t, const void*, std::size_t, int) = nullptr;
        std::size_t (*bound)(std::size_t) = nullptr;
        std::size_t (*decompress)(void*, std::size_t, const void*, std::size_t) = nullptr;
        unsigned long long (*frame_size)(const void*, std::size_t) = nullptr;
        unsigned (*is_error)(std::size_t) = nullptr;
    };

    bool zstd_api(ZstdApi& api, std::string& error) {
        if (api.compress != nullptr)
            return true;
        // Issue #5818: AURA_PKG_LIBZSTD names the library explicitly (a path
        // on machines that keep it outside the loader path).
        const char* override_name = std::getenv("AURA_PKG_LIBZSTD");
        const bool overridden = override_name != nullptr && *override_name != '\0';
        std::string reason;
        if (overridden) {
            // Only an absolute path is accepted: a bare name would be looked
            // up through the loader path, which is what the override avoids.
            const std::string_view chosen(override_name);
            if (!chosen.starts_with('/')) {
                reason = "AURA_PKG_LIBZSTD must be an absolute path";
            } else {
                // The user's own environment names the library to load.
                // NOLINTNEXTLINE(clang-analyzer-optin.taint.GenericTaint)
                api.handle = ::dlopen(override_name, RTLD_LAZY | RTLD_LOCAL);
            }
        } else {
            api.handle = ::dlopen("libzstd.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (api.handle == nullptr) {
                if (const char* why = ::dlerror(); why != nullptr)
                    reason = why;
                api.handle = ::dlopen("libzstd.so", RTLD_LAZY | RTLD_LOCAL);
            }
        }
        if (api.handle == nullptr) {
            if (const char* why = ::dlerror(); reason.empty() && why != nullptr)
                reason = why;
            error = std::format(
                "error: native packages need libzstd.so.1, which could not be loaded ({}); "
                "install the zstd runtime library (Debian/Ubuntu: libzstd1, "
                "Fedora/openEuler: libzstd) or set AURA_PKG_LIBZSTD=/path/to/libzstd.so.1; "
                "run `aura pkg doctor`",
                reason.empty() ? std::string(overridden ? override_name : "libzstd.so.1") : reason);
            return false;
        }
        api.compress = load_symbol<decltype(api.compress)>(api.handle, "ZSTD_compress");
        api.bound = load_symbol<decltype(api.bound)>(api.handle, "ZSTD_compressBound");
        api.decompress = load_symbol<decltype(api.decompress)>(api.handle, "ZSTD_decompress");
        api.frame_size =
            load_symbol<decltype(api.frame_size)>(api.handle, "ZSTD_getFrameContentSize");
        api.is_error = load_symbol<decltype(api.is_error)>(api.handle, "ZSTD_isError");
        if (api.compress == nullptr || api.bound == nullptr || api.decompress == nullptr ||
            api.frame_size == nullptr || api.is_error == nullptr) {
            error = "error: libzstd.so.1 was loaded but lacks the ZSTD_* symbols aura needs; "
                    "run `aura pkg doctor`";
            ::dlclose(api.handle);
            api = ZstdApi{}; // a partial load must not read as available next time
            return false;
        }
        return true;
    }

    ZstdApi& zstd() {
        static ZstdApi api;
        return api;
    }

    bool zstd_compress(const std::string& raw, std::string& out, std::string& error) {
        if (!zstd_api(zstd(), error))
            return false;
        const std::size_t bound = zstd().bound(raw.size());
        out.assign(bound, '\0');
        const std::size_t wrote =
            zstd().compress(out.data(), out.size(), raw.data(), raw.size(), 3);
        if (zstd().is_error(wrote) != 0) {
            error = "error: cannot compress native archive";
            return false;
        }
        out.resize(wrote);
        return true;
    }

    bool zstd_decompress(const std::string& compressed, std::string& out, std::string& error) {
        if (!zstd_api(zstd(), error))
            return false;
        const unsigned long long size = zstd().frame_size(compressed.data(), compressed.size());
        if (size == ~0ULL || size == ~0ULL - 1ULL || size > kMaxArchive) {
            error = "error: zstd frame has no size";
            return false;
        }
        out.assign(static_cast<std::size_t>(size), '\0');
        const std::size_t wrote =
            zstd().decompress(out.data(), out.size(), compressed.data(), compressed.size());
        if (zstd().is_error(wrote) != 0 || wrote != out.size()) {
            error = "error: cannot decompress native archive";
            return false;
        }
        return true;
    }

    void write_octal(char* field, int width, std::uint64_t value) {
        for (int index = 0; index < width; ++index)
            field[index] = '0';
        field[width - 1] = '\0';
        for (int index = width - 2; index >= 0; --index) {
            field[index] = static_cast<char>('0' + static_cast<int>(value & 7U));
            value >>= 3U;
            if (value == 0)
                break;
        }
    }

    bool header_octal(const char* field, int width, std::uint64_t& value) {
        value = 0;
        bool any = false;
        for (int index = 0; index < width; ++index) {
            const char c = field[index];
            if (c == '\0' || c == ' ')
                break;
            if (c < '0' || c > '7')
                return false;
            any = true;
            value = (value << 3U) + static_cast<std::uint64_t>(c - '0');
        }
        return any;
    }

    void ustar_header(char header[512], const std::string& name, std::uint64_t size, int mode) {
        std::memset(header, 0, ::aura::scale::kFiveTwelve);
        std::memcpy(header, name.data(), name.size());
        write_octal(header + ::aura::scale::kHundred, 8, static_cast<std::uint64_t>(mode));
        write_octal(header + 108, 8, 0);
        write_octal(header + 116, 8, 0);
        write_octal(header + 124, 12, size);
        write_octal(header + 136, 12, 0);
        std::memset(header + 148, ' ', 8);
        header[156] = '0';
        std::memcpy(header + 257, "ustar", 5);
        header[263] = '0';
        header[264] = '0';
        unsigned sum = 0;
        for (int index = 0; index < ::aura::scale::kFiveTwelve; ++index)
            sum += static_cast<unsigned char>(header[index]);
        write_octal(header + 148, 7, sum);
        header[154] = '\0';
        header[155] = ' ';
    }

    void append_member(std::string& tar, const std::string& name, const std::string& bytes,
                       int mode) {
        char header[512];
        ustar_header(header, name, bytes.size(), mode);
        tar.append(header, ::aura::scale::kFiveTwelve);
        tar += bytes;
        const std::size_t pad = (512U - (bytes.size() % 512U)) % 512U;
        tar.append(pad, '\0');
    }

    // Issue #5816: one member-name rule for artifacts and source archives;
    // artifacts keep the ustar 100-byte name field as their bound.
    bool safe_member_name(const std::string& name) {
        return guard::safe_member_name(name, ::aura::scale::kHundred);
    }

    struct Member {
        std::string name;
        std::string bytes;
    };

    bool parse_tar(const std::string& tar, std::vector<Member>& out, std::string& error) {
        std::size_t cursor = 0;
        int zero_blocks = 0;
        while (cursor + ::aura::scale::kFiveTwelve <= tar.size()) {
            const char* header = tar.data() + cursor;
            cursor += ::aura::scale::kFiveTwelve;
            bool blank = true;
            for (int index = 0; index < ::aura::scale::kFiveTwelve; ++index) {
                if (header[index] != '\0') {
                    blank = false;
                    break;
                }
            }
            if (blank) {
                ++zero_blocks;
                if (zero_blocks == 2)
                    return true;
                continue;
            }
            zero_blocks = 0;
            const std::string name(header, strnlen(header, ::aura::scale::kHundred));
            unsigned stored = 0;
            for (int index = 0; index < ::aura::scale::kFiveTwelve; ++index) {
                if (index >= 148 && index < 156)
                    stored += static_cast<unsigned char>(' ');
                else
                    stored += static_cast<unsigned char>(header[index]);
            }
            std::uint64_t recorded = 0;
            if (!header_octal(header + 148, 8, recorded) || recorded != stored) {
                error = "error: native archive checksum";
                return false;
            }
            const char type = header[156] == '\0' ? '0' : header[156];
            std::uint64_t size = 0;
            if (!header_octal(header + 124, 12, size) || size > kMaxArchive) {
                error = "error: native archive member";
                return false;
            }
            if (cursor + static_cast<std::size_t>(size) > tar.size()) {
                error = "error: native archive member";
                return false;
            }
            if (type == '0' || type == '\0') {
                if (!safe_member_name(name)) {
                    error = "error: native archive member";
                    return false;
                }
                Member member;
                member.name = name;
                member.bytes.assign(tar.data() + cursor, static_cast<std::size_t>(size));
                out.push_back(std::move(member));
            } else if (type != '5') {
                error = "error: native archive member";
                return false;
            }
            const std::size_t span = (static_cast<std::size_t>(size) + 511U) & ~std::size_t{511};
            cursor += span;
            if (out.size() > ::aura::scale::kBits16) {
                error = "error: native archive member";
                return false;
            }
        }
        error = "error: native archive member";
        return false;
    }

    enum class JKind { Bad, Object, Array, String, Number, Bool };

    struct JVal {
        JKind kind = JKind::Bad;
        std::string text;
        bool boolean = false;
        long long number = 0;
        std::vector<std::string> keys;
        std::vector<JVal> values;
        std::vector<JVal> elements;
    };

    class Json {
    public:
        explicit Json(std::string_view input)
            : text(input) {}

        bool parse(JVal& out, std::string& error) {
            skip();
            if (!value(out, 0, error))
                return false;
            skip();
            if (at != text.size()) {
                error = "error: native manifest json";
                return false;
            }
            return true;
        }

    private:
        std::string_view text;
        std::size_t at = 0;

        void skip() {
            while (at < text.size() &&
                   (text[at] == ' ' || text[at] == '\t' || text[at] == '\n' || text[at] == '\r'))
                ++at;
        }

        bool value(JVal& out, int depth, std::string& error) {
            if (depth > 8 || at >= text.size()) {
                error = "error: native manifest json";
                return false;
            }
            const char c = text[at];
            if (c == '{')
                return object(out, depth, error);
            if (c == '[')
                return array(out, depth, error);
            if (c == '"')
                return string(out, error);
            if (c == 't' || c == 'f')
                return boolean(out, error);
            if (c == '-' || (c >= '0' && c <= '9'))
                return number(out, error);
            error = "error: native manifest json";
            return false;
        }

        bool object(JVal& out, int depth, std::string& error) {
            ++at;
            out.kind = JKind::Object;
            skip();
            if (at < text.size() && text[at] == '}') {
                ++at;
                return true;
            }
            while (at < text.size() && out.keys.size() < ::aura::scale::kBits64) {
                JVal key;
                if (!string(key, error))
                    return false;
                for (const std::string& seen : out.keys) {
                    if (seen == key.text) {
                        error = "error: native manifest json";
                        return false;
                    }
                }
                skip();
                if (at >= text.size() || text[at] != ':') {
                    error = "error: native manifest json";
                    return false;
                }
                ++at;
                skip();
                JVal child;
                if (!value(child, depth + 1, error))
                    return false;
                out.keys.push_back(std::move(key.text));
                out.values.push_back(std::move(child));
                skip();
                if (at < text.size() && text[at] == ',') {
                    ++at;
                    skip();
                    continue;
                }
                if (at < text.size() && text[at] == '}') {
                    ++at;
                    return true;
                }
                error = "error: native manifest json";
                return false;
            }
            error = "error: native manifest json";
            return false;
        }

        bool array(JVal& out, int depth, std::string& error) {
            ++at;
            out.kind = JKind::Array;
            skip();
            if (at < text.size() && text[at] == ']') {
                ++at;
                return true;
            }
            while (at < text.size() && out.elements.size() < ::aura::scale::kBits64) {
                JVal child;
                if (!value(child, depth + 1, error))
                    return false;
                out.elements.push_back(std::move(child));
                skip();
                if (at < text.size() && text[at] == ',') {
                    ++at;
                    skip();
                    continue;
                }
                if (at < text.size() && text[at] == ']') {
                    ++at;
                    return true;
                }
                error = "error: native manifest json";
                return false;
            }
            error = "error: native manifest json";
            return false;
        }

        bool string(JVal& out, std::string& error) {
            if (at >= text.size() || text[at] != '"') {
                error = "error: native manifest json";
                return false;
            }
            ++at;
            out.kind = JKind::String;
            while (at < text.size() && text[at] != '"') {
                if (static_cast<unsigned char>(text[at]) < ::aura::scale::kMask20) {
                    error = "error: native manifest json";
                    return false;
                }
                if (text[at] == '\\') {
                    error = "error: native manifest json";
                    return false;
                }
                out.text.push_back(text[at]);
                ++at;
            }
            if (at >= text.size()) {
                error = "error: native manifest json";
                return false;
            }
            ++at;
            return true;
        }

        bool boolean(JVal& out, std::string& error) {
            out.kind = JKind::Bool;
            if (text.substr(at).starts_with("true")) {
                out.boolean = true;
                at += 4;
                return true;
            }
            if (text.substr(at).starts_with("false")) {
                out.boolean = false;
                at += 5;
                return true;
            }
            error = "error: native manifest json";
            return false;
        }

        bool number(JVal& out, std::string& error) {
            const std::size_t begin = at;
            if (text[at] == '-') {
                error = "error: native manifest json";
                return false;
            }
            if (text[at] == '0' && at + 1 < text.size() && text[at + 1] >= '0' &&
                text[at + 1] <= '9') {
                error = "error: native manifest json";
                return false;
            }
            while (at < text.size() && text[at] >= '0' && text[at] <= '9')
                ++at;
            if (at < text.size() && (text[at] == '.' || text[at] == 'e' || text[at] == 'E')) {
                error = "error: native manifest json";
                return false;
            }
            out.kind = JKind::Number;
            long long number = 0;
            for (std::size_t index = begin; index < at; ++index) {
                const int digit = text[index] - '0';
                if (number > (std::numeric_limits<long long>::max() - digit) / 10) {
                    error = "error: native manifest json";
                    return false;
                }
                number = number * 10 + digit;
            }
            out.number = number;
            return true;
        }
    };

    const JVal* field(const JVal& object, const std::string& key) {
        for (std::size_t index = 0; index < object.keys.size(); ++index) {
            if (object.keys[index] == key)
                return &object.values[index];
        }
        return nullptr;
    }

    struct Export {
        std::string name;
        std::string sig;
    };

    struct LibNeed {
        std::string soname;
        std::string min;
    };

    struct ManifestDoc {
        int abi = 0;
        int value_abi = 0;
        std::string link;
        std::string probe;
        std::string license;
        std::vector<Export> exports;
        std::vector<LibNeed> libs;
    };

    bool parse_manifest_text(const std::string& text, ManifestDoc& doc, std::string& error) {
        Json parser(text);
        JVal root;
        if (!parser.parse(root, error) || root.kind != JKind::Object) {
            if (error.empty())
                error = "error: native manifest json";
            return false;
        }
        for (const std::string& key : root.keys) {
            if (key != "abi" && key != "value_abi" && key != "link" && key != "probe" &&
                key != "exports" && key != "libs" && key != "license") {
                error = std::format("error: native manifest field \"{}\"", key);
                return false;
            }
        }
        const JVal* abi = field(root, "abi");
        const JVal* value_abi = field(root, "value_abi");
        const JVal* link = field(root, "link");
        const JVal* exports = field(root, "exports");
        if (abi == nullptr || abi->kind != JKind::Number || value_abi == nullptr ||
            value_abi->kind != JKind::Number || link == nullptr || link->kind != JKind::String ||
            exports == nullptr || exports->kind != JKind::Array) {
            error = "error: native manifest json";
            return false;
        }
        doc.abi = static_cast<int>(abi->number);
        doc.value_abi = static_cast<int>(value_abi->number);
        doc.link = link->text;
        if (doc.link != "dynamic" && doc.link != "static") {
            error = "error: native manifest link";
            return false;
        }
        const JVal* probe = field(root, "probe");
        if (probe != nullptr) {
            if (probe->kind != JKind::String || probe->text.empty()) {
                error = "error: native manifest json";
                return false;
            }
            doc.probe = probe->text;
        }
        const JVal* license = field(root, "license");
        if (license != nullptr) {
            if (license->kind != JKind::String) {
                error = "error: native manifest json";
                return false;
            }
            doc.license = license->text;
        }
        for (const JVal& item : exports->elements) {
            if (item.kind != JKind::Object) {
                error = "error: native manifest json";
                return false;
            }
            for (const std::string& key : item.keys) {
                if (key != "name" && key != "sig") {
                    error = std::format("error: native manifest field \"{}\"", key);
                    return false;
                }
            }
            const JVal* name = field(item, "name");
            const JVal* sig = field(item, "sig");
            if (name == nullptr || name->kind != JKind::String || sig == nullptr ||
                sig->kind != JKind::String || name->text.empty() || sig->text.empty()) {
                error = "error: native manifest json";
                return false;
            }
            doc.exports.push_back(Export{name->text, sig->text});
        }
        const JVal* libs = field(root, "libs");
        if (libs != nullptr) {
            if (libs->kind != JKind::Array) {
                error = "error: native manifest json";
                return false;
            }
            for (const JVal& item : libs->elements) {
                if (item.kind != JKind::Object) {
                    error = "error: native manifest json";
                    return false;
                }
                for (const std::string& key : item.keys) {
                    if (key != "soname" && key != "min") {
                        error = std::format("error: native manifest field \"{}\"", key);
                        return false;
                    }
                }
                const JVal* soname = field(item, "soname");
                const JVal* min = field(item, "min");
                if (soname == nullptr || soname->kind != JKind::String || min == nullptr ||
                    min->kind != JKind::String || soname->text.empty() || min->text.empty()) {
                    error = "error: native manifest json";
                    return false;
                }
                doc.libs.push_back(LibNeed{soname->text, min->text});
            }
        }
        if (doc.link == "static" && doc.license.empty()) {
            error = "error: static native archive needs a license";
            return false;
        }
        return true;
    }

    bool allow_native(const fs::path& project, const std::string& package, bool& granted,
                      std::string& error) {
        granted = false;
        std::string text;
        if (!read_file(project / "aura.toml", text, error))
            return false;
        bool in_table = false;
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            std::size_t eol = text.find('\n', cursor);
            if (eol == std::string::npos)
                eol = text.size();
            std::string line = trim_copy(std::string_view(text).substr(cursor, eol - cursor));
            cursor = eol < text.size() ? eol + 1 : text.size();
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() == '[') {
                in_table = line == "[allow-native]";
                continue;
            }
            if (!in_table)
                continue;
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = trim_copy(std::string_view(line).substr(0, eq));
            const std::string value = trim_copy(std::string_view(line).substr(eq + 1));
            if (key != package)
                continue;
            if (value == "true")
                granted = true;
            else if (value == "false")
                granted = false;
            else {
                error = "error: allow-native value must be true or false";
                return false;
            }
        }
        return true;
    }

    // Same cache key as aura::cli::package_index_root. Inlined here so this
    // file does not link the CLI index client (it is also built into test
    // binaries). A directory is read in place. A URL, or an unset variable,
    // reads ~/.aura/index/<sha256 of the source>/config.json when that cache
    // exists.
    bool official_keys(std::vector<std::string>& keys, bool& have_index, std::string& error) {
        keys.clear();
        have_index = false;
        const char* env = std::getenv("AURA_PKG_INDEX");
        // Dereference, not env[0]: the pointer-bounds check reads a subscript
        // on a C pointer as arithmetic.
        const bool remote = env == nullptr || *env == '\0' ||
                            std::string_view(env).starts_with("https://") ||
                            std::string_view(env).starts_with("http://");
        fs::path path;
        if (remote) {
            const char* home = std::getenv("HOME");
            if (home == nullptr || *home == '\0')
                return true;
            const std::string source = (env == nullptr || *env == '\0')
                                           ? std::string(aura::cli::kDefaultIndexUrl)
                                           : std::string(env);
            std::string hex;
            if (!sha256_string(source, hex, error))
                return false;
            path = fs::path(home) / ".aura" / "index" / hex / "config.json";
            std::error_code ec;
            if (!fs::is_regular_file(path, ec))
                return true;
            have_index = true;
        } else {
            have_index = true;
            path = fs::path(env) / "config.json";
        }
        std::error_code ec;
        if (!fs::is_regular_file(path, ec))
            return true;
        std::string text;
        if (!read_file(path, text, error))
            return false;
        Json parser(text);
        JVal root;
        std::string parse_error;
        if (!parser.parse(root, parse_error) || root.kind != JKind::Object)
            return true;
        const JVal* listed = field(root, "keys");
        if (listed == nullptr || listed->kind != JKind::Array)
            return true;
        for (const JVal& item : listed->elements) {
            if (item.kind == JKind::String)
                keys.push_back(item.text);
        }
        return true;
    }

    bool signature_ok(const NativeLoad& spec, const std::string& digest_hex, std::string& error) {
        std::uint8_t digest[32];
        std::uint8_t sig[64];
        std::uint8_t key[32];
        if (!decode_hex(digest_hex, ::aura::scale::kBits32, digest) ||
            !decode_prefixed(spec.sig, "ed25519:", ::aura::scale::kBits64, sig) ||
            !decode_prefixed(spec.key, "ed25519:", ::aura::scale::kBits32, key)) {
            error = "error: bad signature";
            return false;
        }
        if (!aura::crypto::ed25519_verify(digest, ::aura::scale::kBits32, sig, key)) {
            error = "error: bad signature";
            return false;
        }
        return true;
    }

    bool gate_archive(const fs::path& project, const std::string& package, const NativeLoad& spec,
                      const std::string& digest_hex, std::string& error) {
        if (spec.local)
            return true;
        const bool official = package.starts_with("aura-");
        if (!spec.sig.empty() || !spec.key.empty()) {
            if (!signature_ok(spec, digest_hex, error))
                return false;
            if (!official)
                return true;
            std::vector<std::string> keys;
            bool have_index = false;
            if (!official_keys(keys, have_index, error))
                return false;
            if (have_index) {
                bool listed = false;
                for (const std::string& key : keys) {
                    if (key == spec.key)
                        listed = true;
                }
                if (!listed) {
                    error = std::format("error: reserved name \"{}\"", package);
                    return false;
                }
            }
            return true;
        }
        if (official) {
            error = std::format(
                "error: native \"{}\" is unsigned; official artifacts must be signed", package);
            return false;
        }
        bool granted = false;
        if (!allow_native(project, package, granted, error))
            return false;
        if (!granted) {
            error = std::format(
                "error: native \"{}\" is unsigned; set [allow-native] {} = true in aura.toml",
                package, package);
            return false;
        }
        return true;
    }

    bool check_library(const std::string& package, const LibNeed& lib, std::string& error) {
        void* handle = ::dlopen(lib.soname.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr) {
            error =
                std::format("error: native \"{}\" needs {} (>= {})", package, lib.soname, lib.min);
            return false;
        }
        ::dlclose(handle);
        return true;
    }

    bool load_object(const fs::path& object, const std::string& package, const ManifestDoc& doc,
                     std::string& error) {
        if (doc.abi != kExtAbi) {
            error = std::format("error: native \"{}\" abi {} does not match {}", package, doc.abi,
                                kExtAbi);
            return false;
        }
        if (doc.value_abi != kValueAbi) {
            error = std::format("error: native \"{}\" value_abi {} does not match {}", package,
                                doc.value_abi, kValueAbi);
            return false;
        }
        if (doc.link == "dynamic") {
            for (const LibNeed& lib : doc.libs) {
                if (!check_library(package, lib, error))
                    return false;
            }
        }
        void* handle = ::dlopen(object.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr) {
            error = std::format("error: cannot load native \"{}\"", package);
            return false;
        }
        for (const Export& exp : doc.exports) {
            if (load_symbol<void*>(handle, exp.name.c_str()) == nullptr) {
                error = std::format("error: native \"{}\" is missing \"{}\"", package, exp.name);
                return false;
            }
        }
        if (!doc.probe.empty()) {
            bool listed = false;
            for (const Export& exp : doc.exports) {
                if (exp.name == doc.probe && exp.sig == "i")
                    listed = true;
            }
            if (!listed) {
                error = std::format("error: native \"{}\" probe \"{}\" is not an i export", package,
                                    doc.probe);
                return false;
            }
            using Probe = int (*)();
            Probe fn = load_symbol<Probe>(handle, doc.probe.c_str());
            if (fn == nullptr) {
                error = std::format("error: native \"{}\" is missing \"{}\"", package, doc.probe);
                return false;
            }
            (void)fn();
        }
        return true;
    }

    bool same_tree(const fs::path& dir, const std::vector<Member>& members) {
        std::error_code ec;
        for (const Member& member : members) {
            const fs::path path = dir / member.name;
            if (!fs::is_regular_file(path, ec))
                return false;
            std::string bytes;
            std::string ignored;
            if (!read_file(path, bytes, ignored) || bytes != member.bytes)
                return false;
        }
        return true;
    }

    bool write_tree(const fs::path& dir, const std::vector<Member>& members, std::string& error) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        if (ec) {
            error = "error: cannot unpack native archive";
            return false;
        }
        for (const Member& member : members) {
            const fs::path path = dir / member.name;
            if (!write_atomic(path, member.bytes, error))
                return false;
            const bool exec = path.extension() == ".so";
            const fs::perms mode =
                exec ? fs::perms::owner_read | fs::perms::owner_exec | fs::perms::group_read |
                           fs::perms::group_exec | fs::perms::others_read | fs::perms::others_exec
                     : fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read;
            fs::permissions(path, mode, fs::perm_options::replace, ec);
        }
        return true;
    }

    struct PackageId {
        std::string name;
        std::string version;
    };

    bool read_package_id(const fs::path& project, PackageId& id, std::string& error) {
        std::string text;
        if (!read_file(project / "aura.toml", text, error))
            return false;
        std::string table;
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            std::size_t eol = text.find('\n', cursor);
            if (eol == std::string::npos)
                eol = text.size();
            std::string line = trim_copy(std::string_view(text).substr(cursor, eol - cursor));
            cursor = eol < text.size() ? eol + 1 : text.size();
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() == '[') {
                if (line.size() >= 2 && line.back() == ']')
                    table = line.substr(1, line.size() - 2);
                else
                    table.clear();
                continue;
            }
            if (table != "package")
                continue;
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = trim_copy(std::string_view(line).substr(0, eq));
            std::string value = trim_copy(std::string_view(line).substr(eq + 1));
            if (value.size() < 2 || value.front() != '"' || value.back() != '"')
                continue;
            value = value.substr(1, value.size() - 2);
            if (key == "name")
                id.name = value;
            else if (key == "version")
                id.version = value;
        }
        if (!package_token(id.name) || !exact_version(id.version)) {
            error = "error: aura pkg build needs [package]";
            return false;
        }
        return true;
    }

    struct LocalEntry {
        std::string name;
        std::string version;
        std::string target;
        std::string sha256;
        std::string path;
    };

    bool unquote(const std::string& raw, std::string& out) {
        if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"')
            return false;
        out = raw.substr(1, raw.size() - 2);
        return out.find('"') == std::string::npos;
    }

    bool load_local_entries(const fs::path& file, std::vector<LocalEntry>& out,
                            std::string& error) {
        std::error_code ec;
        if (!fs::is_regular_file(file, ec))
            return true;
        std::string text;
        if (!read_file(file, text, error))
            return false;
        LocalEntry current;
        bool open = false;
        auto finish = [&]() {
            if (!open)
                return true;
            if (current.name.empty() || current.version.empty() || current.target.empty() ||
                current.sha256.empty() || current.path.empty()) {
                error = "error: aura.lock.local entry is incomplete";
                return false;
            }
            out.push_back(std::move(current));
            current = LocalEntry();
            open = false;
            return true;
        };
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            std::size_t eol = text.find('\n', cursor);
            if (eol == std::string::npos)
                eol = text.size();
            std::string line = trim_copy(std::string_view(text).substr(cursor, eol - cursor));
            cursor = eol < text.size() ? eol + 1 : text.size();
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() == '[') {
                if (!finish())
                    return false;
                if (line != "[[native]]") {
                    error = std::format("error: unsupported lock table {}", line);
                    return false;
                }
                open = true;
                continue;
            }
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = trim_copy(std::string_view(line).substr(0, eq));
            const std::string raw = trim_copy(std::string_view(line).substr(eq + 1));
            if (key == "version" && raw == "1" && !open)
                continue;
            if (!open) {
                error = "error: aura.lock.local entry is incomplete";
                return false;
            }
            std::string value;
            if (!unquote(raw, value)) {
                error = "error: aura.lock.local entry is incomplete";
                return false;
            }
            if (key == "name")
                current.name = value;
            else if (key == "version")
                current.version = value;
            else if (key == "target")
                current.target = value;
            else if (key == "sha256") {
                lower_ascii(value);
                constexpr std::string_view kPrefix = "sha256:";
                if (value.starts_with(kPrefix))
                    value.erase(0, kPrefix.size());
                current.sha256 = value;
            } else if (key == "path") {
                current.path = value;
            } else {
                error = std::format("error: unsupported lock field {}", key);
                return false;
            }
        }
        return finish();
    }

    std::string format_local(const std::vector<LocalEntry>& entries) {
        std::string out = "version = 1\n";
        for (const LocalEntry& entry : entries) {
            out += "\n[[native]]\n";
            out += "name = \"" + entry.name + "\"\n";
            out += "version = \"" + entry.version + "\"\n";
            out += "target = \"" + entry.target + "\"\n";
            out += "sha256 = \"" + entry.sha256 + "\"\n";
            out += "path = \"" + entry.path + "\"\n";
        }
        return out;
    }

    bool run_compiler(const std::vector<std::string>& args, const fs::path& stderr_path,
                      std::string& error) {
        std::vector<std::string> storage = args;
        std::vector<char*> argv;
        argv.reserve(storage.size() + 1);
        for (std::string& arg : storage)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        const pid_t pid = ::fork();
        if (pid < 0) {
            error = "error: cannot run the native compiler";
            return false;
        }
        if (pid == 0) {
            const int fd = ::open(stderr_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                ::dup2(fd, STDERR_FILENO);
                ::close(fd);
            }
            ::dup2(STDERR_FILENO, STDOUT_FILENO);
            ::execvp(argv[0], argv.data());
            _exit(::aura::scale::kOneTwentySeven);
        }
        int status = 0;
        if (::waitpid(pid, &status, 0) < 0) {
            error = "error: cannot run the native compiler";
            return false;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == ::aura::scale::kOneTwentySeven) {
                error = std::format("error: compiler \"{}\" is not available", args.front());
                return false;
            }
            // Carry the compiler's own first line into the refusal. A
            // missing cross libc dev (the crt/libc pair is only a Recommends
            // of the cross gcc) otherwise reads as a bare "failed".
            std::string log_text;
            std::string read_error;
            std::string detail;
            if (read_file(stderr_path, log_text, read_error)) {
                for (std::size_t begin = 0;
                     begin < log_text.size() && detail.size() <= ::aura::scale::kTwoHundred;) {
                    const auto end = log_text.find('\n', begin);
                    const std::size_t stop = end == std::string::npos ? log_text.size() : end;
                    const std::string_view line(log_text.data() + begin, stop - begin);
                    if (!line.empty()) {
                        if (!detail.empty())
                            detail += " | ";
                        detail.append(line.substr(0, ::aura::scale::kTwoHundred));
                    }
                    if (end == std::string::npos)
                        break;
                    begin = end + 1;
                }
            }
            error = std::format("error: compiler \"{}\" failed{}", args.front(),
                                detail.empty() ? std::string() : ": " + detail);
            return false;
        }
        return true;
    }

    std::string compiler_for(const std::string& target) {
        // The host triple is the native driver (`gcc`). Debian only
        // installs the other arch as `<triple>-gcc` (the cross package).
        // Asking an x86 runner for x86_64-linux-gnu-gcc exits 127.
        const std::string host = host_target_name();
        const auto arm = [](const std::string& name) {
            return name == "linux-aarch64-gnu" || name == "linux-arm64-gnu";
        };
        const bool same = (target == "linux-x86_64-gnu" && host == "linux-x86_64-gnu") ||
                          (arm(target) && arm(host));
        if (same)
            return "gcc";
        if (target == "linux-x86_64-gnu")
            return "x86_64-linux-gnu-gcc";
        return "aarch64-linux-gnu-gcc";
    }

    bool known_target(const std::string& target) {
        return target == "linux-x86_64-gnu" || target == "linux-arm64-gnu" ||
               target == "linux-aarch64-gnu";
    }

} // namespace

bool zstd_library_status(std::string& detail) {
    std::string error;
    if (!zstd_api(zstd(), error)) {
        detail = error;
        return false;
    }
    const char* override_name = std::getenv("AURA_PKG_LIBZSTD");
    detail = override_name != nullptr && *override_name != '\0' ? override_name : "libzstd.so.1";
    return true;
}

bool native_recorded_signature_ok(std::string_view sha256_hex, std::string_view sig,
                                  std::string_view key, std::string& error) {
    std::string digest(sha256_hex);
    lower_ascii(digest);
    constexpr std::string_view kPrefix = "sha256:";
    if (digest.starts_with(kPrefix))
        digest.erase(0, kPrefix.size());
    NativeLoad spec;
    spec.sig = std::string(sig);
    spec.key = std::string(key);
    return signature_ok(spec, digest, error);
}

std::string host_target_name() {
    struct utsname info{};
    if (::uname(&info) != 0)
        return "unknown";
    std::string sys = info.sysname;
    std::string mach = info.machine;
    lower_ascii(sys);
    lower_ascii(mach);
    if (mach == "arm64")
        mach = "aarch64";
    if (mach == "amd64")
        mach = "x86_64";
    return sys + "-" + mach + "-gnu";
}

std::string canonical_target_name() {
    const std::string host = host_target_name();
    if (host == "linux-aarch64-gnu")
        return "linux-arm64-gnu";
    return host;
}

bool targets_compatible(std::string_view recorded, std::string_view host) {
    if (recorded == host)
        return true;
    const auto arm = [](std::string_view name) {
        return name == "linux-aarch64-gnu" || name == "linux-arm64-gnu";
    };
    return arm(recorded) && arm(host);
}

std::string native_object_name(const std::string& package) {
    return "lib" + underscore_name(package) + "_ext.so";
}

bool native_archive_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    char magic[4]{};
    in.read(magic, 4);
    if (in.gcount() != 4)
        return false;
    return static_cast<unsigned char>(magic[0]) == 0x28 &&
           static_cast<unsigned char>(magic[1]) == 0xb5 &&
           static_cast<unsigned char>(magic[2]) == 0x2f &&
           static_cast<unsigned char>(magic[3]) == 0xfd;
}

bool read_local_native(const fs::path& project, const std::string& name, const std::string& version,
                       bool& found, LocalNative& out, std::string& error) {
    found = false;
    std::vector<LocalEntry> entries;
    if (!load_local_entries(project / "aura.lock.local", entries, error))
        return false;
    const std::string host = host_target_name();
    const LocalEntry* match = nullptr;
    for (const LocalEntry& entry : entries) {
        if (entry.name != name || entry.version != version)
            continue;
        if (!targets_compatible(entry.target, host))
            continue;
        if (entry.target == host) {
            match = &entry;
            break;
        }
        if (match == nullptr)
            match = &entry;
    }
    if (match == nullptr)
        return true;
    found = true;
    out.target = match->target;
    out.sha256 = match->sha256;
    out.path = match->path;
    return true;
}

bool accept_native_archive(const fs::path& project, const std::string& package,
                           const NativeLoad& spec, const fs::path& archive, std::string& error) {
    std::string bytes;
    if (!read_file(archive, bytes, error))
        return false;
    std::string digest;
    if (!sha256_string(bytes, digest, error))
        return false;
    lower_ascii(digest);
    std::string expect = spec.sha256;
    lower_ascii(expect);
    constexpr std::string_view kPrefix = "sha256:";
    if (expect.starts_with(kPrefix))
        expect.erase(0, kPrefix.size());
    if (digest != expect) {
        error = std::format("error: artifact sha256 mismatch for \"{}\" {}\nexpected {}\nactual {}",
                            package, spec.target, expect, digest);
        return false;
    }
    if (!gate_archive(project, package, spec, digest, error))
        return false;
    std::string tar;
    if (!zstd_decompress(bytes, tar, error))
        return false;
    std::vector<Member> members;
    if (!parse_tar(tar, members, error))
        return false;
    const std::string object_name = native_object_name(package);
    const Member* object = nullptr;
    const Member* manifest = nullptr;
    for (const Member& member : members) {
        if (member.name == object_name)
            object = &member;
        else if (member.name == "MANIFEST.json")
            manifest = &member;
    }
    if (object == nullptr || manifest == nullptr) {
        error = std::format("error: native \"{}\" archive is missing {} or MANIFEST.json", package,
                            object_name);
        return false;
    }
    ManifestDoc doc;
    if (!parse_manifest_text(manifest->bytes, doc, error))
        return false;
    const fs::path dir = archive.string() + ".d";
    std::error_code ec;
    if (fs::is_directory(dir, ec)) {
        if (!same_tree(dir, members)) {
            error = std::format("error: native payload mismatch for \"{}\"", package);
            return false;
        }
    } else if (!write_tree(dir, members, error)) {
        return false;
    }
    return load_object(dir / object_name, package, doc, error);
}

bool call_native_object(const fs::path& object, const std::string& package, std::string_view symbol,
                        int& value, std::string& error) {
    void* handle = ::dlopen(object.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        error = std::format("error: cannot load native \"{}\"", package);
        return false;
    }
    const std::string name(symbol);
    using Probe = int (*)();
    Probe fn = load_symbol<Probe>(handle, name.c_str());
    if (fn == nullptr) {
        error = std::format("error: native \"{}\" is missing \"{}\"", package, name);
        return false;
    }
    value = fn();
    return true;
}

bool build_native_package(const fs::path& project, const std::string& requested,
                          const fs::path& dest_dir, BuiltArtifact& built, std::string& error) {
    PackageId id;
    if (!read_package_id(project, id, error))
        return false;
    const std::string target = requested.empty() ? canonical_target_name() : requested;
    if (!known_target(target)) {
        error = std::format("error: unknown target \"{}\"", target);
        return false;
    }
    const fs::path source = project / "native" / "ext.c";
    std::error_code ec;
    if (!fs::is_regular_file(source, ec)) {
        error = "error: native/ext.c is missing";
        return false;
    }
    const fs::path manifest_path = project / "native" / "MANIFEST.json";
    std::string manifest_text;
    if (fs::is_regular_file(manifest_path, ec)) {
        if (!read_file(manifest_path, manifest_text, error))
            return false;
    } else {
        const std::string probe = underscore_name(id.name) + "_probe";
        manifest_text =
            std::format("{{\"abi\":{},\"value_abi\":{},\"link\":\"dynamic\",\"probe\":\"{}\","
                        "\"exports\":[{{\"name\":\"{}\",\"sig\":\"i\"}}],"
                        "\"libs\":[{{\"soname\":\"libc.so.6\",\"min\":\"2.34\"}}]}}",
                        kExtAbi, kValueAbi, probe, probe);
    }
    ManifestDoc doc;
    if (!parse_manifest_text(manifest_text, doc, error))
        return false;
    const fs::path scratch =
        fs::temp_directory_path(ec) / std::format("aura-native-{}-{}", ::getpid(), id.name);
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);
    if (ec) {
        error = "error: cannot create a native build directory";
        return false;
    }
    const fs::path object = scratch / native_object_name(id.name);
    const fs::path log_path = scratch / "compiler.txt";
    const std::string compiler = compiler_for(target);
    if (!run_compiler({compiler, "-shared", "-fPIC", "-O2", "-o", object.string(), source.string()},
                      log_path, error)) {
        fs::remove_all(scratch, ec);
        return false;
    }
    std::string tar;
    std::string object_bytes;
    if (!read_file(object, object_bytes, error)) {
        fs::remove_all(scratch, ec);
        return false;
    }
    append_member(tar, native_object_name(id.name), object_bytes, 0755);
    append_member(tar, "MANIFEST.json", manifest_text, 0644);
    tar.append(::aura::scale::kOneK, '\0');
    std::string compressed;
    if (!zstd_compress(tar, compressed, error)) {
        fs::remove_all(scratch, ec);
        return false;
    }
    const fs::path dest_root = dest_dir.empty() ? project / "dist" : dest_dir;
    const fs::path dest = dest_root / std::format("{}-{}-{}.tar.zst", id.name, id.version, target);
    std::string digest;
    if (!sha256_string(compressed, digest, error)) {
        fs::remove_all(scratch, ec);
        return false;
    }
    if (fs::is_regular_file(dest, ec)) {
        std::string previous;
        std::string previous_digest;
        if (!read_file(dest, previous, error) || !sha256_string(previous, previous_digest, error)) {
            fs::remove_all(scratch, ec);
            return false;
        }
        if (previous_digest != digest) {
            fs::remove_all(scratch, ec);
            error = "error: artifact overwrite";
            return false;
        }
    } else if (!write_atomic(dest, compressed, error)) {
        fs::remove_all(scratch, ec);
        return false;
    }
    fs::remove_all(scratch, ec);
    std::vector<LocalEntry> entries;
    if (!load_local_entries(project / "aura.lock.local", entries, error))
        return false;
    bool replaced = false;
    std::error_code abs_ec;
    const fs::path absolute_path = fs::absolute(dest, abs_ec);
    const std::string absolute = (abs_ec ? dest : absolute_path).string();
    for (LocalEntry& entry : entries) {
        if (entry.name == id.name && entry.version == id.version && entry.target == target) {
            entry.sha256 = digest;
            entry.path = absolute;
            replaced = true;
        }
    }
    if (!replaced) {
        LocalEntry entry;
        entry.name = id.name;
        entry.version = id.version;
        entry.target = target;
        entry.sha256 = digest;
        entry.path = absolute;
        entries.push_back(std::move(entry));
    }
    if (!write_atomic(project / "aura.lock.local", format_local(entries), error))
        return false;
    built.path = absolute;
    built.sha256 = digest;
    built.target = target;
    built.url = file_url(dest);
    return true;
}

} // namespace aura::pkg
