#include "mjbase/decompile/java.hpp"

#include "libca/fs/file_util.hpp"

#include <cstdio>
#include <filesystem>
#include <utility>
#include <vector>

namespace {

constexpr auto usage = "Usage: mjbase-decompile <input.class> [-o <output.java>]\n";

int run(int argc, std::filesystem::path::value_type** argv)
{
    std::filesystem::path input;
    std::filesystem::path output;
    bool readOptions = true;
    for (int i = 1; i < argc; ++i) {
        const std::filesystem::path argument(argv[i]);
        if (readOptions && (argument == "-h" || argument == "--help")) {
            std::fputs(usage, stdout);
            return 0;
        }
        if (readOptions && argument == "--") {
            readOptions = false;
            continue;
        }
        if (readOptions && (argument == "-o" || argument == "--output")) {
            if (!output.empty() || i + 1 == argc || argv[i + 1][0] == 0) {
                std::fputs(usage, stderr);
                return 2;
            }
            output = argv[++i];
            continue;
        }
        if (argument.empty() || !input.empty() ||
            (readOptions && argument.native().front() == '-')) {
            std::fputs(usage, stderr);
            return 2;
        }
        input = argument;
    }
    if (input.empty()) {
        std::fputs(usage, stderr);
        return 2;
    }

    const ca::fs::Path inputPath(input);
    auto bytes = ca::fs::FileUtil::read_all_bytes(inputPath);
    if (bytes.is_err()) {
        const auto error = ca::fs::to_string(bytes.unwrap_err());
        std::fprintf(stderr, "Cannot read %s: %s\n", inputPath.to_utf8_lossy().c_str(), error.c_str());
        return 1;
    }
    auto file = std::move(bytes).unwrap();
    std::vector<ca::u8> classBytes(file.len());
    if (!classBytes.empty() && file.copy_to_slice(classBytes.data(), classBytes.size()).is_err()) {
        std::fputs("Cannot read class bytes.\n", stderr);
        return 1;
    }

    auto result = mjbase::decompile::decompile(classBytes);
    if (result.is_err()) {
        std::fprintf(stderr, "Cannot decode class %s.\n", inputPath.to_utf8_lossy().c_str());
        return 1;
    }
    const auto decompiled = std::move(result).unwrap();
    const auto& source = decompiled.source;
    if (output.empty()) {
        if (std::fwrite(source.data(), 1, source.byte_length(), stdout) != source.byte_length() ||
            std::fflush(stdout) != 0) {
            std::fputs("Cannot write source to stdout.\n", stderr);
            return 1;
        }
    } else {
        std::error_code error;
        if (std::filesystem::equivalent(input, output, error)) {
            std::fputs("Input and output refer to the same file.\n", stderr);
            return 1;
        }
        const ca::fs::Path outputPath(output);
        const auto written = ca::fs::FileUtil::atomic_write_bytes(
            outputPath, ca::core::ByteSlice(source.data(), source.byte_length()));
        if (written.is_err()) {
            const auto message = ca::fs::to_string(written.unwrap_err());
            std::fprintf(stderr, "Cannot write %s: %s\n",
                         outputPath.to_utf8_lossy().c_str(), message.c_str());
            return 1;
        }
    }

    if (decompiled.failedBlocks != 0) {
        std::fprintf(stderr, "%zu basic block(s) could not be translated. See FAILED comments.\n",
                     decompiled.failedBlocks);
    }
    return 0;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
#else
int main(int argc, char** argv)
#endif
{
    return run(argc, argv);
}
