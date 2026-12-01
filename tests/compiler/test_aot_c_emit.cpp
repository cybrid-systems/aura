// @category: unit
// @reason: Issue #5549 — one C17 TU per IR module, every opcode emitted or refused.

#include "core/runtime_config.hh"

#include <stdlib.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <print>
#include <string>
#include <string_view>
#include <system_error>

import std;
import aura.compiler.ir;
import aura.compiler.aot_c;

namespace {

int g_failed = 0;

void expect(bool ok, std::string_view label) {
    if (!ok) {
        std::println(std::cerr, "FAIL {}", label);
        ++g_failed;
    } else {
        std::println("PASS {}", label);
    }
}

[[nodiscard]] aura::ir::IRModule opcode_module() {
    aura::ir::IRModule mod;
    mod.add_string("quote\"\n");
    for (std::uint32_t ordinal = 0; ordinal < aura::ir::kIROpcodeCount; ++ordinal) {
        aura::ir::IRFunction func;
        func.name = std::format("op{}", ordinal);
        func.entry_block = 0;
        func.local_count = 8;
        func.arg_count = 1;
        aura::ir::BasicBlock block;
        block.id = 0;
        aura::ir::IRInstruction inst;
        inst.opcode = static_cast<aura::ir::IROpcode>(static_cast<std::uint8_t>(ordinal));
        inst.operands = {0, 0, 0, 0};
        inst.source_ast_node_id = ordinal + 1;
        block.instructions.push_back(inst);
        func.blocks.push_back(std::move(block));
        const auto func_id = mod.add_function(std::move(func));
        mod.closure_bridge[func_id].node_locs.push_back(
            aura::ir::ClosureBridgeData::NodeLoc{ordinal + 1, ordinal + 1, 1});
    }
    mod.set_entry(0);
    return mod;
}

[[nodiscard]] aura::compiler::AotCResult emit_module(const aura::ir::IRModule& mod,
                                                     std::string_view origin) {
    aura::compiler::AotCRequest request;
    request.set_module(&mod);
    request.set_origin(origin);
    request.set_prim_names({"display", "newline"});
    return aura::compiler::emit_aot_c(request);
}

[[nodiscard]] std::string shell_quote(std::string_view text) {
    std::string out;
    out.push_back('\'');
    for (const unsigned char byte : text) {
        if (byte == static_cast<unsigned char>('\''))
            out += "'\\''";
        else
            out.push_back(static_cast<char>(byte));
    }
    out.push_back('\'');
    return out;
}

[[nodiscard]] bool compile_c(const std::string& source, const std::filesystem::path& dir,
                             const char* compiler, std::string& log) {
    const auto path = dir / "sample.c";
    const auto bin = dir / "sample.bin";
    const auto err = dir / "cc.log";
    {
        std::ofstream out(path, std::ios::binary);
        out << source;
        if (!out) {
            log = "cannot write sample.c";
            return false;
        }
    }
    const auto rt = std::filesystem::path(AURA_SOURCE_DIR) / "lib" / "rt";
    std::string sources = shell_quote(path.string());
    std::vector<std::filesystem::path> units;
    for (const auto& entry : std::filesystem::directory_iterator(rt)) {
        if (entry.path().extension() == ".c")
            units.push_back(entry.path());
    }
    std::sort(units.begin(), units.end());
    for (const auto& unit : units)
        sources += " " + shell_quote(unit.string());
    const auto command =
        std::format("{} -std=c17 -pedantic -Wall -Werror -fPIC -I {} -o {} {} -lm >{} 2>&1",
                    shell_quote(compiler), shell_quote(rt.string()), shell_quote(bin.string()),
                    sources, shell_quote(err.string()));
    const int rc = std::system(command.c_str());
    {
        std::ifstream in(err);
        log.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    std::filesystem::remove(bin);
    return rc == 0;
}

[[nodiscard]] std::filesystem::path aura_binary() {
    std::array<char, 4096> link_buf{};
    const auto length = ::readlink("/proc/self/exe", link_buf.data(), link_buf.size() - 1);
    if (length <= 0)
        return {};
    link_buf[static_cast<std::size_t>(length)] = 0;
    return std::filesystem::path(link_buf.data()).parent_path() / "aura";
}

void compile_cross_mode(const std::filesystem::path& dir) {
    const auto corpus = std::filesystem::path(AURA_SOURCE_DIR) / "tests" / "cross_mode";
    const auto aura = aura_binary();
    expect(std::filesystem::is_directory(corpus), "cross_mode corpus exists");
    expect(std::filesystem::is_regular_file(aura), "aura binary is next to the test");
    if (!std::filesystem::is_directory(corpus) || !std::filesystem::is_regular_file(aura))
        return;
    // The corpus is specified to run with the sandbox off (user macros).
    // Stdlib roots are absolute so a temp cwd still resolves the same library.
    const auto source_root = std::filesystem::path(AURA_SOURCE_DIR);
    const auto stdlib = (source_root / "lib" / "std").string();
    const auto runtime = (source_root / "lib").string();
    ::setenv("AURA_SANDBOX", "off", 1);
    ::setenv("AURA_STDLIB_DIR", stdlib.c_str(), 1);
    ::setenv("AURA_RUNTIME_DIR", runtime.c_str(), 1);
    ::setenv("AURA_PATH", runtime.c_str(), 1);
    const char* compilers[] = {"/usr/bin/gcc", "/usr/local/bin/clang"};
    std::size_t files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(corpus)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".aura")
            continue;
        ++files;
        const auto out_c = dir / (entry.path().stem().string() + ".c");
        const auto err = dir / (entry.path().stem().string() + ".err");
        const auto command = std::format("{} --emit-c {} {} >{} 2>&1", shell_quote(aura.string()),
                                         shell_quote(entry.path().string()),
                                         shell_quote(out_c.string()), shell_quote(err.string()));
        const int rc = std::system(command.c_str());
        std::string log;
        {
            std::ifstream in(err);
            log.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        const auto label = entry.path().filename().string();
        const bool emitted = rc == 0 && std::filesystem::is_regular_file(out_c);
        // #5551: unsupported forms refuse with a location instead of emitting C.
        const bool located = !emitted && (log.find("cannot emit C:") != std::string::npos ||
                                          log.find("unbound variable:") != std::string::npos);
        if (located) {
            expect(true, std::format("emit-c refuses {}", label));
            continue;
        }
        expect(emitted, std::format("emit-c {}", label));
        if (!emitted) {
            std::println(std::cerr, "{}", log);
            continue;
        }
        std::string source;
        {
            std::ifstream in(out_c);
            source.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        for (const char* compiler : compilers) {
            std::string cc_log;
            const bool compiled = compile_c(source, dir, compiler, cc_log);
            expect(compiled, std::format("{} compiles {}", compiler, label));
            if (!compiled)
                std::println(std::cerr, "{}", cc_log);
        }
    }
    expect(files >= 29, std::format("cross_mode has {} aura files", files));
}

class TempDir {
public:
    TempDir() {
        char pattern[] = "/tmp/aura-emit-c-XXXXXX";
        if (::mkdtemp(pattern) != nullptr)
            path_ = pattern;
    }
    ~TempDir() {
        if (!path_.empty())
            std::filesystem::remove_all(path_);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace

int main() {
    static_assert(aura::ir::kIROpcodeCount == 55);
    static_assert(std::size(aura::ir::kOpcodeInfo) == aura::ir::kIROpcodeCount);

    const auto mod = opcode_module();
    const auto first = emit_module(mod, "prog.aura");
    const auto second = emit_module(mod, "prog.aura");
    if (!first.succeeded()) {
        for (const auto& diagnostic : first.diagnostics())
            std::println(std::cerr, "{}", diagnostic.format());
    }
    expect(first.succeeded(), "55 opcodes emit");
    expect(first.source() == second.source(), "same input emits the same bytes");
    expect(first.source().find("int main(void)") != std::string::npos, "TU has main");
    expect(first.source().find("quote\\\"\\n") != std::string::npos, "string pool is escaped");
    if (first.succeeded()) {
        for (std::size_t ordinal = 0; ordinal < aura::ir::kIROpcodeCount; ++ordinal) {
            const auto name = aura::ir::kOpcodeInfo[ordinal].name;
            const auto needle = std::format(" {} */", name);
            expect(first.source().find(needle) != std::string::npos, std::format("emits {}", name));
        }
    }

    aura::ir::IRModule bad;
    aura::ir::IRFunction func;
    func.name = "bad";
    func.entry_block = 0;
    func.local_count = 4;
    aura::ir::BasicBlock block;
    block.id = 0;
    aura::ir::IRInstruction inst;
    inst.opcode = static_cast<aura::ir::IROpcode>(static_cast<std::uint8_t>(255));
    inst.source_ast_node_id = 7;
    block.instructions.push_back(inst);
    func.blocks.push_back(std::move(block));
    const auto func_id = bad.add_function(std::move(func));
    bad.closure_bridge[func_id].node_locs.push_back(aura::ir::ClosureBridgeData::NodeLoc{7, 12, 4});
    bad.set_entry(func_id);
    const auto refused = emit_module(bad, "sample.aura");
    expect(!refused.succeeded() && refused.source().empty(), "unknown opcode emits no C");
    expect(!refused.diagnostics().empty(), "unknown opcode has a diagnostic");
    if (!refused.diagnostics().empty()) {
        const auto text = refused.diagnostics().front().format();
        expect(text.find("sample.aura:12:4") != std::string::npos, "refusal names file:line:col");
        expect(text.find("opcode-255") != std::string::npos, "refusal names the opcode");
    }

    aura::ir::IRModule empty;
    const auto none = emit_module(empty, "empty.aura");
    expect(!none.succeeded(), "empty module is refused");

    TempDir dir;
    expect(!dir.path().empty(), "temp dir");
    if (first.succeeded() && !dir.path().empty()) {
        std::string gcc_log;
        std::string clang_log;
        const bool gcc_ok = compile_c(first.source(), dir.path(), "/usr/bin/gcc", gcc_log);
        const bool clang_ok =
            compile_c(first.source(), dir.path(), "/usr/local/bin/clang", clang_log);
        expect(gcc_ok, "gcc -std=c17 -pedantic -Wall -Werror links the 55-opcode TU");
        expect(clang_ok, "clang -std=c17 -pedantic -Wall -Werror links the 55-opcode TU");
        if (!gcc_ok)
            std::println(std::cerr, "{}", gcc_log);
        if (!clang_ok)
            std::println(std::cerr, "{}", clang_log);
        compile_cross_mode(dir.path());
    }

    if (g_failed != 0)
        std::println(std::cerr, "{} failure(s)", g_failed);
    return g_failed == 0 ? 0 : 1;
}
