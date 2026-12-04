// Tool 3 of the Metal renderer plan (Documentation/METAL_RENDERER_PLAN.md):
// ahead-of-time Xenos shader -> Metal Shading Language batch translator.
//
// For each input file it finds Xbox 360 compiled shader containers (the D3D shader format:
// first word 0x102A11xx, bit 0 = vertex shader; container layout as in the public MIT-licensed
// XenosRecomp), takes each shader's microcode and
//   1. analyses it with ReXGlue's Shader::AnalyzeUcode,
//   2. translates it to SPIR-V with ReXGlue's SPIRVShaderTranslator (the translator the iPad
//      build runs today through MoltenVK),
//   3. converts the SPIR-V to Metal Shading Language with SPIRV-Cross (iOS, MSL 3.0).
// .xex/.dll inputs are decoded with ReXGlue's XEX loader first; other files are scanned as raw.
//
// Output: COUNTS ONLY (stages passed, failures by category, shader features). Shader code, MSL
// and disassembly are never printed. --keep-msl DIR writes the MSL files, for private use only.
// Each shader runs in a child process, so a crash in one counts as a failure, not a stop.
//
// usage: nfsmw_shader_batch [--keep-msl DIR] [--json OUT] file...

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <xxhash.h>

#include <spirv_msl.hpp>

#include <rex/string/text.h>
#include "filesystem/xex_image.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"

namespace {

using rex::u8;
using rex::u32;
using rex::u64;

u32 Be32(const u8* p) {
  return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | u32(p[3]);
}

struct Found {
  bool vertex;
  std::vector<u8> ucode;  // big-endian microcode bytes
};

struct ScanStats {
  u32 containers = 0;
  u32 bad_layout = 0;
  u32 size_not_multiple_of_12 = 0;
};

// XenosRecomp's container rule: flags 0x102A11xx, virtualSize + physicalSize fits in the file,
// the words at +0x1C and +0x20 are zero. Shader header at +shaderOffset: physicalOffset, size.
// Microcode at container + virtualSize + physicalOffset.
void Scan(const u8* data, size_t size, std::vector<Found>& out, ScanStats& st) {
  const size_t kHeader = 0x24;
  size_t i = 0;
  while (size >= kHeader && i + kHeader <= size) {
    const u8* p = data + i;
    const u32 flags = Be32(p);
    if ((flags & 0xFFFFFF00u) != 0x102A1100u) {
      i += 4;
      continue;
    }
    const u64 virt = Be32(p + 4), phys = Be32(p + 8);
    const u64 total = virt + phys;
    if (total == 0 || total > size - i || Be32(p + 0x1C) != 0 || Be32(p + 0x20) != 0) {
      i += 4;
      continue;
    }
    ++st.containers;
    const u64 shader_offset = Be32(p + 0x18);
    bool ok = shader_offset + 8 <= virt;
    u64 ucode_offset = 0, ucode_size = 0;
    if (ok) {
      ucode_offset = virt + Be32(p + shader_offset);
      ucode_size = Be32(p + shader_offset + 4);
      ok = ucode_size >= 12 && ucode_size % 4 == 0 && ucode_offset + ucode_size <= total;
    }
    if (!ok) {
      ++st.bad_layout;
    } else {
      if (ucode_size % 12 != 0) {
        ++st.size_not_multiple_of_12;
      }
      Found f;
      f.vertex = (flags & 1) != 0;
      f.ucode.assign(p + ucode_offset, p + ucode_offset + ucode_size);
      out.push_back(std::move(f));
    }
    i += (total + 3) & ~u64(3);
  }
}

bool ReadFile(const std::string& path, std::vector<u8>& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  return true;
}

// Decodes an XEX file into its memory image; false if the file is not an XEX.
bool DecodeXex(const std::vector<u8>& file, std::vector<u8>& image, std::string& error) {
  auto parsed = rex::filesystem::XEXImage::Parse(std::span<const u8>(file.data(), file.size()));
  if (!parsed) {
    error = parsed.error().GetDescription();
    return false;
  }
  auto& xex = *parsed;
  image.assign(std::max<size_t>(xex.GetImageSize(), file.size()), 0);
  auto decoded = xex.Decode(std::span<const u8>(file.data(), file.size()),
                            std::span<u8>(image.data(), image.size()));
  if (!decoded) {
    error = decoded.error().GetDescription();
    return false;
  }
  return true;
}

// Result of one shader, written by the child process through a pipe.
struct Result {
  u8 analyzed = 0;
  u8 spirv_done = 0;
  u8 spirv_valid = 0;
  u8 msl_done = 0;
  u8 memexport = 0;
  u8 dynamic_addressing = 0;
  u8 kills_pixels = 0;
  u8 writes_depth = 0;
  u32 translator_errors = 0;
  u32 translator_fatal = 0;
  u32 spirv_words = 0;
  u32 msl_bytes = 0;
  u32 texture_bindings = 0;
  char msl_error[96] = {};
};

Result TranslateOne(const Found& f, u64 hash, const std::string& keep_msl_dir) {
  Result r;
  std::vector<u32> dwords(f.ucode.size() / 4);
  std::memcpy(dwords.data(), f.ucode.data(), dwords.size() * 4);
  rex::gpu::Shader shader(f.vertex ? rex::xenos::ShaderType::kVertex : rex::xenos::ShaderType::kPixel,
                          hash, dwords.data(), dwords.size(), std::endian::big);
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm, std::string());
  r.analyzed = shader.IsUcodeAnalyzed() ? 1 : 0;
  r.memexport = shader.GetMemExportEMWritten() ? 1 : 0;
  r.dynamic_addressing = shader.HasRegisterDynamicAddressing() ? 1 : 0;
  r.kills_pixels = shader.DoesKillPixels() ? 1 : 0;
  r.writes_depth = shader.IsDepthWritten() ? 1 : 0;
  r.texture_bindings = static_cast<u32>(shader.GetTextureBindings().size());
  if (!r.analyzed) return r;

  // Same translator set-up as ReXGlue's Vulkan pipeline cache, with every device feature on
  // (Apple GPUs through MoltenVK have them) and no fragment shader interlock.
  rex::gpu::SPIRVShaderTranslator translator(rex::gpu::SPIRVShaderTranslator::Features(true),
                                             true, true, false);
  // The program's register count comes from GPU state at draw time; 64 is the safe upper bound.
  const u32 dyn = shader.GetDynamicAddressableRegisterCount(63);
  const u64 modification = f.vertex ? translator.GetDefaultVertexShaderModification(dyn)
                                    : translator.GetDefaultPixelShaderModification(dyn);
  auto* translation = shader.GetOrCreateTranslation(modification);
  if (!translation) return r;
  r.spirv_done = translator.TranslateAnalyzedShader(*translation) ? 1 : 0;
  r.spirv_valid = translation->IsValid() ? 1 : 0;
  for (const auto& e : translation->GetErrors()) {
    ++r.translator_errors;
    r.translator_fatal += e.is_fatal ? 1 : 0;
  }
  const auto& bin = translation->GetTranslatedBinary();
  r.spirv_words = static_cast<u32>(bin.size() / 4);
  if (!r.spirv_done || !r.spirv_valid || bin.size() < 20 || bin.size() % 4) return r;

  std::vector<u32> words(bin.size() / 4);
  std::memcpy(words.data(), bin.data(), bin.size());
  try {
    spirv_cross::CompilerMSL msl(std::move(words));
    auto options = msl.get_msl_options();
    options.platform = spirv_cross::CompilerMSL::Options::iOS;
    options.set_msl_version(3, 0);
    msl.set_msl_options(options);
    const std::string source = msl.compile();
    r.msl_done = 1;
    r.msl_bytes = static_cast<u32>(source.size());
    if (!keep_msl_dir.empty()) {
      char name[64];
      std::snprintf(name, sizeof(name), "%016llX.%s.metal", static_cast<unsigned long long>(hash),
                    f.vertex ? "vs" : "ps");
      std::ofstream(std::filesystem::path(keep_msl_dir) / name) << source;
    }
  } catch (const std::exception& e) {
    // SPIRV-Cross messages name the unsupported feature, never shader content. Drop digits so
    // the same kind of failure groups together.
    std::string m;
    for (const char* c = e.what(); *c && m.size() < sizeof(r.msl_error) - 1; ++c) {
      m += (*c >= '0' && *c <= '9') ? '#' : *c;
    }
    std::snprintf(r.msl_error, sizeof(r.msl_error), "%s", m.c_str());
  }
  return r;
}

// Runs TranslateOne in a child process. Returns false if the child crashed.
bool RunIsolated(const Found& f, u64 hash, const std::string& keep, Result& out, int& signal_no) {
  int fds[2];
  if (pipe(fds) != 0) return false;
  std::fflush(nullptr);
  pid_t pid = fork();
  if (pid == 0) {
    close(fds[0]);
    Result r = TranslateOne(f, hash, keep);
    ssize_t w = write(fds[1], &r, sizeof(r));
    _exit(w == static_cast<ssize_t>(sizeof(r)) ? 0 : 3);
  }
  close(fds[1]);
  size_t got = 0;
  while (got < sizeof(out)) {
    ssize_t n = read(fds[0], reinterpret_cast<char*>(&out) + got, sizeof(out) - got);
    if (n <= 0) break;
    got += static_cast<size_t>(n);
  }
  close(fds[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  signal_no = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
  return got == sizeof(out) && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

struct Totals {
  u32 total = 0, analyzed = 0, spirv = 0, spirv_valid = 0, with_errors = 0, with_fatal = 0;
  u32 msl = 0, crashed = 0, memexport = 0, dynamic = 0, kills = 0, depth = 0;
  u64 spirv_words = 0, msl_bytes = 0;
};

}  // namespace

int main(int argc, char** argv) {
  std::string keep_msl, json_out;
  std::vector<std::string> inputs;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--keep-msl" && i + 1 < argc) {
      keep_msl = argv[++i];
    } else if (a == "--json" && i + 1 < argc) {
      json_out = argv[++i];
    } else {
      inputs.push_back(a);
    }
  }
  if (inputs.empty()) {
    std::fprintf(stderr, "usage: nfsmw_shader_batch [--keep-msl DIR] [--json OUT] file...\n");
    return 2;
  }
  if (!keep_msl.empty()) std::filesystem::create_directories(keep_msl);

  std::vector<Found> all;
  std::map<u64, size_t> unique;  // ucode hash -> index into all
  std::string report;
  auto line = [&](const std::string& s) {
    report += s;
    report += '\n';
  };
  line("## Shader batch (Xenos -> SPIR-V -> Metal Shading Language)");
  line("");
  line("Counts only. No shader code, MSL or disassembly.");
  line("");
  line("| Input | Decoded as | Containers | Bad layout | Size not x12 |");
  line("|---|---|---:|---:|---:|");
  for (const auto& path : inputs) {
    std::vector<u8> file;
    const std::string base = std::filesystem::path(path).filename().string();
    if (!ReadFile(path, file)) {
      line("| " + base + " | unreadable | - | - | - |");
      continue;
    }
    std::vector<u8> image;
    std::string err, kind = "raw";
    if (file.size() >= 4 && (Be32(file.data()) == 0x58455832u || Be32(file.data()) == 0x58455831u)) {
      if (DecodeXex(file, image, err)) {
        kind = "XEX image";
      } else {
        kind = "XEX (decode failed: " + err.substr(0, 60) + ")";
        image = file;
      }
    } else {
      image = file;
    }
    ScanStats st;
    std::vector<Found> found;
    Scan(image.data(), image.size(), found, st);
    for (auto& f : found) {
      const u64 h = XXH3_64bits(f.ucode.data(), f.ucode.size()) ^ (f.vertex ? 1ull : 0ull);
      if (unique.emplace(h, all.size()).second) all.push_back(std::move(f));
    }
    line("| " + base + " | " + kind + " | " + std::to_string(st.containers) + " | " +
         std::to_string(st.bad_layout) + " | " + std::to_string(st.size_not_multiple_of_12) + " |");
  }

  Totals t[2];  // 0 = pixel, 1 = vertex
  std::map<std::string, u32> msl_errors;
  std::map<int, u32> crash_signals;
  for (const auto& [hash, index] : unique) {
    const Found& f = all[index];
    Totals& x = t[f.vertex ? 1 : 0];
    ++x.total;
    Result r;
    int sig = 0;
    if (!RunIsolated(f, hash, keep_msl, r, sig)) {
      ++x.crashed;
      ++crash_signals[sig];
      continue;
    }
    x.analyzed += r.analyzed;
    x.spirv += r.spirv_done;
    x.spirv_valid += r.spirv_valid;
    x.with_errors += r.translator_errors ? 1 : 0;
    x.with_fatal += r.translator_fatal ? 1 : 0;
    x.msl += r.msl_done;
    x.memexport += r.memexport;
    x.dynamic += r.dynamic_addressing;
    x.kills += r.kills_pixels;
    x.depth += r.writes_depth;
    x.spirv_words += r.spirv_words;
    x.msl_bytes += r.msl_bytes;
    if (r.spirv_valid && !r.msl_done) ++msl_errors[r.msl_error[0] ? r.msl_error : "(no message)"];
  }

  line("");
  line("| Stage | Vertex shaders | Pixel shaders | All |");
  line("|---|---:|---:|---:|");
  auto row = [&](const char* name, u32 Totals::*m) {
    line(std::string("| ") + name + " | " + std::to_string(t[1].*m) + " | " + std::to_string(t[0].*m) +
         " | " + std::to_string(t[1].*m + t[0].*m) + " |");
  };
  row("Unique shaders found", &Totals::total);
  row("Microcode analysed", &Totals::analyzed);
  row("Translated to SPIR-V", &Totals::spirv);
  row("SPIR-V marked valid", &Totals::spirv_valid);
  row("... with translator warnings", &Totals::with_errors);
  row("... with fatal translator errors", &Totals::with_fatal);
  row("**Converted to MSL (clean)**", &Totals::msl);
  row("Crashed (child process)", &Totals::crashed);
  row("Use memory export", &Totals::memexport);
  row("Use dynamic register addressing", &Totals::dynamic);
  row("Kill pixels", &Totals::kills);
  row("Write depth", &Totals::depth);
  line("");
  line("Average SPIR-V size: " +
       std::to_string((t[0].spirv_words + t[1].spirv_words) * 4 /
                      std::max<u32>(1, t[0].spirv + t[1].spirv)) +
       " bytes; average MSL size: " +
       std::to_string((t[0].msl_bytes + t[1].msl_bytes) / std::max<u32>(1, t[0].msl + t[1].msl)) +
       " bytes.");
  if (!msl_errors.empty()) {
    line("");
    line("| SPIR-V -> MSL failure (SPIRV-Cross message, digits as #) | Shaders |");
    line("|---|---:|");
    for (const auto& [m, n] : msl_errors) line("| " + m + " | " + std::to_string(n) + " |");
  }
  if (!crash_signals.empty()) {
    line("");
    for (const auto& [s, n] : crash_signals)
      line("- Crashed with signal " + std::to_string(s) + ": " + std::to_string(n));
  }
  std::fputs(report.c_str(), stdout);

  if (!json_out.empty()) {
    std::ofstream j(json_out);
    j << "{\"unique\":" << (t[0].total + t[1].total) << ",\"vertex\":" << t[1].total
      << ",\"pixel\":" << t[0].total << ",\"analyzed\":" << (t[0].analyzed + t[1].analyzed)
      << ",\"spirv_valid\":" << (t[0].spirv_valid + t[1].spirv_valid)
      << ",\"msl\":" << (t[0].msl + t[1].msl) << ",\"crashed\":" << (t[0].crashed + t[1].crashed)
      << "}\n";
  }
  return 0;
}
