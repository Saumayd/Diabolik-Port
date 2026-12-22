#include "vitarecomp/common.hpp"
#include "vitarecomp/nid_registry.hpp"
#include "vitarecomp/program_analysis.hpp"
#include "vitarecomp/vita_elf.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>

namespace {

std::string json_escape(const std::string &s) {
    std::string out;
    for (char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += c; break;
        }
    }
    return out;
}

std::string sanitize_ident(const std::string &s) {
    std::string out;
    for (char c : s) {
        out += (std::isalnum(static_cast<unsigned char>(c)) || c == '_') ? c : '_';
    }
    return out;
}

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc < 2 || argc > 4) {
            std::cerr << "Usage: vita_analyze <decrypted eboot.bin / ELF> [report.json] [load_base_hex]\n";
            return 2;
        }
        const std::filesystem::path input = argv[1];
        const std::filesystem::path output = argc >= 3 ? argv[2] : "vita_report.json";
        std::uint32_t load_base = vitarecomp::kDefaultVitaLoadBase;
        if (argc == 4) load_base = static_cast<std::uint32_t>(std::stoul(argv[3], nullptr, 0));

        const auto elf = vitarecomp::VitaElfImage::from_file(input);
        vitarecomp::GuestMemory memory;
        elf.load_into(memory, load_base);
        const auto relocs = elf.apply_relocations(memory, load_base);
        const auto mod = elf.find_module_info(memory, load_base);

        vitarecomp::NidRegistry nids;
        const char *nids_csv = std::getenv("VITARECOMP_NIDS_CSV");
#if defined(VITARECOMP_DEFAULT_NIDS_CSV)
        if (nids_csv == nullptr) nids_csv = VITARECOMP_DEFAULT_NIDS_CSV;
#endif
        if (nids_csv != nullptr && std::filesystem::is_regular_file(nids_csv)) {
            nids.load_csv(nids_csv);
        }

        std::vector<vitarecomp::VitaImport> imports;
        if (mod) imports = elf.scan_imports(memory, *mod, load_base);
        const auto program = vitarecomp::analyze_program(elf, memory, load_base);

        if (std::getenv("VITARECOMP_UNDEF_STATS") != nullptr) {
            std::map<std::uint32_t, std::size_t> undef_counts;
            for (const auto &fn : program.functions) {
                for (const auto &insn : fn.instructions) {
                    if (insn.kind == vitarecomp::ArmOpcodeKind::Undef) {
                        const std::uint32_t sig = insn.is_thumb32 ? (insn.raw & 0xFFF00FF0u)
                                                                  : (insn.mode == vitarecomp::IsaMode::Thumb ? (insn.raw & 0xFF00u) : (insn.raw & 0x0FF000F0u));
                        ++undef_counts[sig];
                    }
                }
            }
            std::vector<std::pair<std::size_t, std::uint32_t>> sorted;
            for (const auto &[sig, cnt] : undef_counts) sorted.emplace_back(cnt, sig);
            std::sort(sorted.rbegin(), sorted.rend());
            std::cout << "Top Undef signatures:\n";
            for (std::size_t i = 0; i < std::min<std::size_t>(25u, sorted.size()); ++i) {
                std::cout << "  " << vitarecomp::hex32(sorted[i].second) << " : " << sorted[i].first << "\n";
            }
        }

        const std::filesystem::path parent = output.parent_path().empty() ? std::filesystem::path(".") : output.parent_path();
        std::filesystem::create_directories(parent);
        const auto stem = parent / output.stem();

        // 1. Imports CSV
        {
            std::ofstream out(stem.string() + "_imports.csv");
            out << "library,module_nid,nid,name,stub_address\n";
            for (const auto &imp : imports) {
                out << imp.library << ',' << vitarecomp::hex32(imp.module_nid) << ',' << vitarecomp::hex32(imp.nid)
                    << ',' << nids.resolve(imp.library, imp.nid).value_or("") << ','
                    << vitarecomp::hex32(imp.stub_address) << '\n';
            }
        }

        // 2. Discovered functions CSV
        {
            std::ofstream out(stem.string() + "_functions_auto.csv");
            out << "name,address,mode,instructions,basic_blocks,direct_calls,indirect_branches,unsupported,truncated\n";
            for (const auto &fn : program.functions) {
                out << fn.name << ',' << vitarecomp::hex32(fn.entry) << ','
                    << (fn.entry_mode == vitarecomp::IsaMode::Thumb ? "thumb" : "arm") << ','
                    << fn.instructions.size() << ',' << fn.block_starts.size() << ','
                    << fn.direct_calls.size() << ',' << fn.indirect_branch_sites.size() << ','
                    << fn.unsupported_count << ',' << (fn.truncated ? "true" : "false") << '\n';
            }
        }

        // 3. Auto-generated HLE stub registration header
        {
            std::ofstream out(stem.string() + "_hle_stubs.hpp");
            out << "#pragma once\n#include \"vitarecomp/runtime.hpp\"\n\n"
                << "// Auto-generated by vita_analyze from " << elf.source_name() << "\n"
                << "inline void register_discovered_stub_placeholders(vitarecomp::Runtime &rt) {\n";
            for (const auto &imp : imports) {
                const auto name = nids.resolve(imp.library, imp.nid).value_or("nid_" + vitarecomp::hex32(imp.nid).substr(2));
                out << "    // " << imp.library << "::" << sanitize_ident(name) << " (" << vitarecomp::hex32(imp.nid)
                    << ") @ " << vitarecomp::hex32(imp.stub_address) << "\n";
            }
            out << "    (void)rt;\n}\n";
        }

        // 4. JSON summary report
        std::map<std::string, std::size_t> lib_counts;
        for (const auto &imp : imports) ++lib_counts[imp.library];

        std::ofstream json(output);
        json << "{\n"
             << "  \"source\": \"" << json_escape(elf.source_name()) << "\",\n"
             << "  \"elf_type\": \"" << vitarecomp::hex32(elf.type()) << "\",\n"
             << "  \"machine\": " << elf.machine() << ",\n"
             << "  \"flags\": \"" << vitarecomp::hex32(elf.flags()) << "\",\n"
             << "  \"effective_entry\": \"" << vitarecomp::hex32(elf.effective_entry(memory, load_base)) << "\",\n"
             << "  \"module_name\": \"" << json_escape(mod ? mod->name : "") << "\",\n"
             << "  \"relocations\": { \"total\": " << relocs.total << ", \"applied\": " << relocs.applied
             << ", \"unsupported\": " << relocs.unsupported << ", \"invalid\": " << relocs.invalid << " },\n"
             << "  \"imports_total\": " << imports.size() << ",\n"
             << "  \"functions_discovered\": " << program.functions.size() << ",\n"
             << "  \"instructions_decoded\": " << program.total_instructions << ",\n"
             << "  \"unsupported_instructions\": " << program.total_unsupported << ",\n"
             << "  \"libraries\": {\n";
        std::size_t idx = 0;
        for (const auto &[lib, count] : lib_counts) {
            json << "    \"" << json_escape(lib) << "\": " << count << (++idx < lib_counts.size() ? "," : "") << "\n";
        }
        json << "  }\n}\n";

        std::cout << "Analyzed " << elf.source_name() << ": " << program.functions.size() << " functions, "
                  << program.total_instructions << " instructions (" << program.total_unsupported << " unsupported), "
                  << imports.size() << " imports. Report written to " << output.string() << "\n";
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }
}
