// SPDX-FileCopyrightText: 2026 Octarine Club
// SPDX-License-Identifier: MIT
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "Reflector.h"
#include "TestBuildConfig.h"
#include "TestHarness.h"

namespace {
using octarine::test::Check;
using octarine::test::CheckEq;
namespace fs = std::filesystem;

std::vector<std::uint8_t> ReadBinaryFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void TestReflectValidRepoShaders() {
  const fs::path shadersDir(OCTARINE_SHADERS_DIR);
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"palette_flash", "palette_flash.frag.spv"},
      {"pixel_outline", "pixel_outline.frag.spv"},
  };

  for (const auto& [name, filename] : cases) {
    const fs::path spvPath = shadersDir / filename;
    const auto bytes = ReadBinaryFile(spvPath);
    Check(!bytes.empty(), "Loaded prebuilt SPIR-V fixture " + filename);

    octarine::shaderc::ReflectedShader reflected{};
    reflected.name = name;
    reflected.sourcePath = "shaders/" + name + ".slang";
    reflected.sourceLang = "slang";
    reflected.contentHash = octarine::shaderc::ComputeSha256Hex(bytes);

    std::vector<std::string> errors;
    const bool ok = octarine::shaderc::ReflectAndValidateSpirv(bytes, filename, reflected, errors);
    Check(ok && errors.empty(), "ReflectAndValidateSpirv succeeds on " + filename);
    Check(reflected.numSamplers >= 1U && reflected.numSamplers <= octarine::shaderc::kMaxSamplers,
          filename + " reflects valid sampler count");
    Check(reflected.numUniformBuffers <= 1U, filename + " reflects <= 1 uniform buffer");

    const std::string emittedJson = octarine::shaderc::SerializeShaderJson(reflected);
    std::vector<std::string> jsonErrors;
    Check(octarine::shaderc::ValidateManualShaderJsonString(emittedJson, name + ".shader.json", jsonErrors) &&
              jsonErrors.empty(),
          "SerializeShaderJson output for " + filename + " validates cleanly");
  }
}

void TestReflectMalformedAndTruncatedSpirv() {
  octarine::shaderc::ReflectedShader out{};
  std::vector<std::string> errors;

  // Empty buffer
  Check(!octarine::shaderc::ReflectAndValidateSpirv({}, "empty.spv", out, errors) && !errors.empty(),
        "Rejects empty SPIR-V buffer");

  // Non-4-byte-aligned buffer
  errors.clear();
  const std::vector<std::uint8_t> oddSize(23U, 0x00U);
  Check(!octarine::shaderc::ReflectAndValidateSpirv(oddSize, "odd.spv", out, errors) && !errors.empty(),
        "Rejects non-word-aligned SPIR-V buffer");

  // Bad magic number (20 bytes = 5 words)
  errors.clear();
  const std::vector<std::uint8_t> badMagic(20U, 0xAAU);
  Check(!octarine::shaderc::ReflectAndValidateSpirv(badMagic, "bad_magic.spv", out, errors) && !errors.empty(),
        "Rejects SPIR-V with invalid magic number");

  // Regression: orphaned OpSourceContinued with out-of-bounds word_count (found by fuzz_shaderc).
  errors.clear();
  const std::vector<std::uint8_t> opSourceContinuedRepro = {
      0x03U, 0x02U, 0x23U, 0x07U, 0x00U, 0x00U, 0x01U, 0x00U, 0x28U, 0x00U, 0xEFU, 0x00U,
      0x01U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x11U, 0x00U, 0x02U, 0x00U, 0x35U, 0x00U,
  };
  Check(
      !octarine::shaderc::ReflectAndValidateSpirv(opSourceContinuedRepro, "repro.spv", out, errors) && !errors.empty(),
      "Rejects orphaned/truncated OpSourceContinued SPIR-V without OOB read");

  // Regression: malformed 1-word OpFunction causing DestroyParser null-deref (found by fuzz_shaderc).
  errors.clear();
  const std::vector<std::uint8_t> shortOpFunctionRepro = {
      0x03U, 0x02U, 0x23U, 0x07U, 0x00U, 0x00U, 0x01U, 0x00U, 0x00U, 0x00U, 0x21U, 0x00U, 0xEFU, 0x00U, 0x00U, 0x00U,
      0x00U, 0x00U, 0x00U, 0x00U, 0x36U, 0x00U, 0x01U, 0x00U, 0xF8U, 0x00U, 0x01U, 0x00U, 0x37U, 0x00U, 0x01U, 0x00U,
  };
  Check(
      !octarine::shaderc::ReflectAndValidateSpirv(shortOpFunctionRepro, "short_fn.spv", out, errors) && !errors.empty(),
      "Rejects malformed 1-word OpFunction SPIR-V without DestroyParser null deref");

  // Regression: OpEntryPoint with undefined interface variable IDs causing null pointer-overflow
  // in spvReflectDestroyShaderModule cleanup (found by fuzz_shaderc).
  errors.clear();
  const std::vector<std::uint8_t> badEntryInterfaceRepro = {
      0x03U, 0x02U, 0x23U, 0x07U, 0x00U, 0x00U, 0x01U, 0x00U, 0x00U, 0x00U, 0x28U, 0x00U, 0xEFU, 0x00U, 0x00U,
      0x00U, 0x01U, 0x00U, 0x00U, 0x00U, 0x0FU, 0x00U, 0x06U, 0x00U, 0x04U, 0x00U, 0x00U, 0x00U, 0x02U, 0x00U,
      0x00U, 0x00U, 0x02U, 0x00U, 0x00U, 0x01U, 0x00U, 0x0EU, 0x00U, 0x01U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
      0x00U, 0x04U, 0x00U, 0x01U, 0x00U, 0x0EU, 0x00U, 0x01U, 0x00U, 0x01U, 0x00U, 0x0EU, 0x00U, 0x01U, 0x00U,
  };
  Check(!octarine::shaderc::ReflectAndValidateSpirv(badEntryInterfaceRepro, "bad_entry_iface.spv", out, errors) &&
            !errors.empty(),
        "Rejects OpEntryPoint with undefined interface variable IDs without cleanup UB");

  // Truncated valid SPIR-V header/body
  const auto fullSpv = ReadBinaryFile(fs::path(OCTARINE_SHADERS_DIR) / "palette_flash.frag.spv");
  if (fullSpv.size() >= 64U) {
    errors.clear();
    const std::vector<std::uint8_t> truncated(fullSpv.begin(), fullSpv.begin() + 48);
    Check(!octarine::shaderc::ReflectAndValidateSpirv(truncated, "truncated.spv", out, errors) && !errors.empty(),
          "Rejects truncated SPIR-V binary cleanly");
  }
}

void TestManualShaderJsonValidation() {
  std::vector<std::string> errors;

  const std::string validJson =
      R"({"schema_version":1,"name":"ok","resources":{"num_samplers":2,"num_uniform_buffers":1},)"
      R"("uniform_buffers":[{"size":32,"fields":[)"
      R"({"name":"a","type":"float","offset":0,"size":4},)"
      R"({"name":"b","type":"vec2","offset":8,"size":8},)"
      R"({"name":"c","type":"vec4","offset":16,"size":16}]}]})";
  Check(octarine::shaderc::ValidateManualShaderJsonString(validJson, "valid.shader.json", errors) && errors.empty(),
        "Valid std140 shader manifest passes validation");

  const std::vector<std::pair<std::string, std::string>> invalidCases = {
      {"malformed JSON", "{not valid json"},
      {"non-object root", "[1,2,3]"},
      {"unsupported schema_version", R"({"schema_version":2,"name":"x","resources":{"num_samplers":1}})"},
      {"empty name", R"({"schema_version":1,"name":"","resources":{"num_samplers":1}})"},
      {"vec3 rejected",
       R"({"schema_version":1,"name":"v3","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
       R"("uniform_buffers":[{"size":16,"fields":[{"name":"v","type":"vec3","offset":0,"size":12}]}]})"},
      {"bool rejected",
       R"({"schema_version":1,"name":"b","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
       R"("uniform_buffers":[{"size":16,"fields":[{"name":"flag","type":"bool","offset":0,"size":4}]}]})"},
      {"misaligned vec2",
       R"({"schema_version":1,"name":"al","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
       R"("uniform_buffers":[{"size":16,"fields":[{"name":"v","type":"vec2","offset":4,"size":8}]}]})"},
      {"16-byte boundary crossing",
       R"({"schema_version":1,"name":"x16","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
       R"("uniform_buffers":[{"size":32,"fields":[{"name":"v","type":"vec2","offset":12,"size":8}]}]})"},
      {"exceeds block size",
       R"({"schema_version":1,"name":"oob","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
       R"("uniform_buffers":[{"size":16,"fields":[{"name":"m","type":"mat4","offset":0,"size":64}]}]})"},
      {">256B UBO", R"({"schema_version":1,"name":"big","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
                    R"("uniform_buffers":[{"size":272,"fields":[]}]})"},
      {">5 samplers", R"({"schema_version":1,"name":"s6","resources":{"num_samplers":6,"num_uniform_buffers":0}})"},
      {">1 UBO", R"({"schema_version":1,"name":"u2","resources":{"num_samplers":1,"num_uniform_buffers":2}})"},
      {"wrongly typed fields",
       R"({"schema_version":1,"name":"wt","resources":{"num_samplers":"1","num_uniform_buffers":null},)"
       R"("uniform_buffers":[{"size":"bad","fields":[{"name":7,"type":true,"offset":"0","size":null}]}]})"},
      {"uint32 offset wrap overflow",
       R"({"schema_version":1,"name":"wrap","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
       R"("uniform_buffers":[{"size":16,"fields":[{"name":"v","type":"vec4","offset":4294967280,"size":16}]}]})"},
      {"uint64 UBO size truncation",
       R"({"schema_version":1,"name":"u64size","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
       R"("uniform_buffers":[{"size":4294967312,"fields":[]}]})"},
      {"uint64 num_samplers truncation",
       R"({"schema_version":1,"name":"u64samp","resources":{"num_samplers":4294967296,"num_uniform_buffers":0}})"},
      {"uint64 num_uniform_buffers truncation",
       R"({"schema_version":1,"name":"u64ubo","resources":{"num_samplers":1,"num_uniform_buffers":4294967296}})"},
      {"uint64 field offset truncation",
       R"({"schema_version":1,"name":"u64off","resources":{"num_samplers":1,"num_uniform_buffers":1},)"
       R"("uniform_buffers":[{"size":16,"fields":[{"name":"v","type":"float","offset":4294967296,"size":4}]}]})"},
      {"uint64 schema_version truncation",
       R"({"schema_version":4294967297,"name":"u64ver","resources":{"num_samplers":1}})"},
  };

  for (const auto& [desc, payload] : invalidCases) {
    errors.clear();
    Check(!octarine::shaderc::ValidateManualShaderJsonString(payload, desc, errors) && !errors.empty(),
          "Manual JSON validator rejects: " + desc);
  }

  // Missing file path rejected cleanly.
  errors.clear();
  const fs::path missingPath = fs::temp_directory_path() / "octarine_missing_shaderc_manifest_xyz.shader.json";
  Check(!octarine::shaderc::ValidateManualShaderJson(missingPath, errors) && !errors.empty(),
        "ValidateManualShaderJson rejects missing file path");
}

void TestMergeBackendsAndSha256() {
  const fs::path tmpDir = fs::temp_directory_path() / "octarine_shaderc_reflector_test";
  std::error_code ec;
  fs::remove_all(tmpDir, ec);
  fs::create_directories(tmpDir, ec);

  const fs::path existingPath = tmpDir / "fx.shader.json";
  {
    std::ofstream out(existingPath, std::ios::trunc);
    out << R"({"schema_version":1,"name":"fx","backends":{"msl":{"file":"fx.frag.msl","entrypoint":"main0","override":true},"spv":{"file":"fx.frag.spv","entrypoint":"main"}}})";
  }

  octarine::shaderc::ReflectedShader merged{};
  merged.name = "fx";
  merged.backends["dxil"] = octarine::shaderc::ReflectedBackend{"fx.frag.dxil", "main", false};
  octarine::shaderc::MergeExistingBackends(existingPath, merged);

  Check(merged.backends.contains("dxil") && merged.backends.contains("msl") && merged.backends.contains("spv"),
        "MergeExistingBackends preserves existing backends alongside newly compiled ones");
  Check(merged.backends["msl"].isOverride, "MergeExistingBackends retains override=true flag");

  // Missing or corrupted existing JSON does not throw or corrupt current backends.
  octarine::shaderc::MergeExistingBackends(tmpDir / "nonexistent.shader.json", merged);
  CheckEq(merged.backends.size(), std::size_t{3}, "MergeExistingBackends ignores missing file cleanly");

  // Regression: SerializeShaderJson must not throw on non-UTF-8 SPIR-V symbol names (found by fuzz_shaderc).
  merged.samplers.push_back(octarine::shaderc::ReflectedSampler{"bad_\xFF\xFE_sampler", 2U, 0U, true, 0U});
  const std::string sanitizedJson = octarine::shaderc::SerializeShaderJson(merged);
  Check(!sanitizedJson.empty(), "SerializeShaderJson handles non-UTF-8 symbol names without throwing");

  fs::remove_all(tmpDir, ec);

  // NIST SHA-256 test vectors.
  CheckEq(octarine::shaderc::ComputeSha256Hex({}),
          std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
          "ComputeSha256Hex matches NIST empty vector");
  const std::vector<std::uint8_t> abc = {'a', 'b', 'c'};
  CheckEq(octarine::shaderc::ComputeSha256Hex(abc),
          std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
          "ComputeSha256Hex matches NIST 'abc' vector");
}

}  // namespace

int main() {
  try {
    TestReflectValidRepoShaders();
    TestReflectMalformedAndTruncatedSpirv();
    TestManualShaderJsonValidation();
    TestMergeBackendsAndSha256();
    return octarine::test::ReportSummary("ShadercReflectorTest");
  } catch (const std::exception& e) {
    std::cerr << "[FAIL] Unhandled exception in ShadercReflectorTest: " << e.what() << "\n";
    return 1;
  }
}
