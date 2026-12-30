/*
 * patchnar - NAR stream patcher for Android compatibility
 *
 * Reads a NAR from stdin, patches ELF binaries, symlinks, and scripts,
 * and writes the modified NAR to stdout.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "nar.h"
#include "android_syscalls.h"
#include "elf.h"
#include "patchelf.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <getopt.h>
#include <iostream>
#include <map>
#include <memory>
#include <unordered_set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Source-highlight's language map and inference, to tell what a file is
#include "source_patcher.h"

// Configuration (compile-time constants from configure)
static const std::string prefix = INSTALL_PREFIX;
// (glibc replacement is now handled uniformly through --mappings; the
// standard glibc -> android glibc pair is just another entry there.)

// Runtime configuration
static bool debugMode = false;

// Additional paths to prefix in script strings
// Default includes /nix/var/ which is commonly needed for nix daemon scripts
static std::vector<std::string> addPrefixToPaths = {"/nix/var/"};



// Byte-level path mappings.  Applied to raw NAR/ELF content buffers
// (applyPathMappings) where the substring at a given offset must be
// replaced in place; requires OLD and NEW to be the same length so binary
// offsets in ELF `.rodata` etc. stay stable.  On Android, NEW is an alias
// under /data/data/<app id>/@/: a real symlink the kernel resolves, which
// is what a static ELF or a raw system call needs, as neither goes through
// the path translation of the Android glibc.
// e.g. "/nix/store/abc...-bash-5.2" -> "/data/data/a.x/@/xyz...bash-5.2"
static std::map<std::string, std::string> pathMappings;

// Structural path mappings.  Applied through length-flexible machinery
// (patchelf setInterpreter / modifyRPath, NAR symlink target strings,
// source-highlight for scripts, shebang text) so OLD and NEW may differ
// in length.  NEW is the full real filesystem path (under
// installationDir) — no symlink hop needed at runtime for interp/RPATH.
// e.g. "/data/data/a.x/@/xyz...bash-5.2" -> "/data/data/a.x/files/usr/nix/store/def...-bash-5.2"
static std::map<std::string, std::string> realPathMappings;

// The store paths among layer 1's OLD, by hash.  A hash is told the way Nix
// tells a reference: 32 characters of its base-32 alphabet, wherever they
// stand.  Filled from the two tables above once the options are read.
static constexpr std::string_view STORE_DIR = "/nix/store/";
static constexpr size_t HASH_LEN = 32;

struct MappedPath {
    std::string name;     // what follows the hash: "-bash-5.2"
    std::string alias;    // layer 1's NEW, as long as STORE_DIR + hash + name
    std::string newBase;  // "<hash><name>" of the path NEW stands for, if known
};

struct StringHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
};
static std::unordered_map<std::string, MappedPath, StringHash, std::equal_to<>> mappedPaths;

// Layer 1 pairs whose OLD is not a store path: these are searched for.
static std::vector<std::pair<std::string, std::string>> otherMappings;

// "<hash><name>" of the mapped paths whose new name is of another length
// (glibc, replaced by the Android one), to what replaces it where a text
// may change length.
static std::map<std::string, std::string> renamedPaths;


// Extensions to skip entirely (don't even call source-highlight)
// These are documentation, binary, or compressed files that never need patching
static const std::unordered_set<std::string> SKIP_EXTENSIONS = {
    // Documentation
    ".html", ".htm", ".xhtml", ".css", ".svg",
    // Images
    ".png", ".jpg", ".jpeg", ".gif", ".ico", ".webp", ".bmp",
    // Compressed/archives
    ".xz", ".gz", ".bz2", ".zst", ".zip", ".tar", ".7z",
    // Fonts
    ".ttf", ".otf", ".woff", ".woff2", ".eot",
    // Other binary/doc formats
    ".pdf", ".ps", ".dvi", ".info", ".texi", ".texinfo",
    // Haddock/Haskell docs
    ".haddock", ".hi", ".o", ".a", ".so", ".dylib",
};




// Whitelist of language files worth tokenizing for string literal patching
// These are script/config files that may contain /nix/store paths
// Default: shell scripts only; extensible via --add-lang option
static std::unordered_set<std::string> patchableLangFiles = {
    "sh.lang",
    "zsh.lang",
};

static void debug(const char* format, ...)
{
    if (debugMode) {
        va_list ap;
        va_start(ap, format);
        vfprintf(stderr, format, ap);
        va_end(ap);
    }
}

// Check if file should be skipped based on extension (non-patchable files)
static inline bool shouldSkipByExtension(const std::string& filename)
{
    std::string ext = getExtension(filename);
    return !ext.empty() && SKIP_EXTENSIONS.count(ext) > 0;
}




// Add a single BYTE-LEVEL mapping.  Validates full-path length match —
// required for byte-safe in-place substitution in NAR/ELF content buffers.
static void addMapping(const std::string& oldPath, const std::string& newPath)
{
    if (oldPath.length() == newPath.length()) {
        debug("  mapping: %s -> %s\n", oldPath.c_str(), newPath.c_str());
        pathMappings.emplace(oldPath, newPath);
    } else {
        std::cerr << "patchnar: warning: skipping mapping " << oldPath
                  << " -> " << newPath << " (length mismatch: "
                  << oldPath.length() << " vs " << newPath.length() << ")\n";
    }
}

// Add a single STRUCTURAL mapping.  No length check — used by patchelf,
// source-highlight, and NAR symlink-string builders, all of which accept
// any target length.
static void addRealMapping(const std::string& oldPath, const std::string& newPath)
{
    debug("  real mapping: %s -> %s\n", oldPath.c_str(), newPath.c_str());
    realPathMappings.emplace(oldPath, newPath);
}

// Parse "OLD NEW"-per-line file into a caller-supplied consumer.
template<class Add>
static void loadMappingsFile(const std::string& filename, Add&& add)
{
    std::ifstream file(filename);
    if (!file) {
        std::cerr << "patchnar: warning: cannot open mappings file: " << filename << "\n";
        return;
    }

    std::string line;
    while (std::getline(file, line)) {
        if (line.empty()) continue;

        size_t space = line.find(' ');
        if (space == std::string::npos) continue;

        add(line.substr(0, space), line.substr(space + 1));
    }
}

static void loadMappings(const std::string& filename)
{
    loadMappingsFile(filename, addMapping);
    debug("patchnar: loaded %zu path mappings\n", pathMappings.size());
}

static void loadRealMappings(const std::string& filename)
{
    loadMappingsFile(filename, addRealMapping);
    debug("patchnar: loaded %zu real path mappings\n", realPathMappings.size());
}

// Replace every occurrence of each OLD by its NEW, one mapping after the
// other.  Returns whether anything changed.
static bool applyMappings(std::string& str,
                          const std::map<std::string, std::string>& mappings)
{
    bool modified = false;

    for (const auto& [oldPath, newPath] : mappings) {
        size_t pos = 0;
        while ((pos = str.find(oldPath, pos)) != std::string::npos) {
            str.replace(pos, oldPath.length(), newPath);
            pos += newPath.length();
            modified = true;
        }
    }
    return modified;
}

static bool isHashChar(unsigned char c)
{
    static const auto alphabet = [] {
        std::array<bool, 256> is{};
        for (unsigned char ch : std::string_view("0123456789abcdfghijklmnpqrsvwxyz"))
            is[ch] = true;
        return is;
    }();
    return alphabet[c];
}

// The hash of "/nix/store/<hash>-<name>...", or nothing for another text.
static std::string_view storeHash(std::string_view path)
{
    if (!path.starts_with(STORE_DIR) || path.size() <= STORE_DIR.size() + HASH_LEN
        || path[STORE_DIR.size() + HASH_LEN] != '-')
        return {};
    auto hash = path.substr(STORE_DIR.size(), HASH_LEN);
    return std::all_of(hash.begin(), hash.end(), isHashChar) ? hash : std::string_view{};
}

// Sort layer 1 into the store paths, found by their hash, and the rest.
static void indexMappings()
{
    for (const auto& [oldPath, newPath] : pathMappings) {
        auto hash = storeHash(oldPath);
        if (hash.empty() || oldPath.find('/', STORE_DIR.size()) != std::string::npos) {
            otherMappings.emplace_back(oldPath, newPath);
            continue;
        }

        // The path NEW stands for is itself, or what layer 2 makes of it.
        auto real = realPathMappings.find(newPath);
        std::string_view target = real != realPathMappings.end() ? real->second : newPath;
        auto store = target.rfind(STORE_DIR);
        std::string newBase;
        if (store != target.npos && !storeHash(target.substr(store)).empty()) {
            newBase = target.substr(store + STORE_DIR.size());
        }

        std::string oldBase = oldPath.substr(STORE_DIR.size());
        if (!newBase.empty() && newBase.size() != oldBase.size()) {
            renamedPaths.emplace(oldBase, newBase);
        }
        mappedPaths.emplace(hash, MappedPath{
            .name = oldBase.substr(HASH_LEN),
            .alias = newPath,
            .newBase = std::move(newBase),
        });
    }
}

// Rewrite every mapped store path in a buffer, in place.  The search is the
// one Nix makes for references, so nothing it leaves is a reference to a
// mapped path: a window holding a character outside the alphabet holds no
// hash, and is skipped up to that character.
//
// "/nix/store/<hash><name>" becomes the alias, which layer 2 or the kernel
// takes on to the patched path.  A hash in other company is replaced by
// the patched path's own, with the name where that is of the same length:
// a relative symlink "../../<hash><name>/lib/x.so", "nix/store/..." without
// its first slash in a .pyc, a directory named after the path.
static bool rewriteHashes(char* data, size_t size)
{
    bool modified = false;
    if (mappedPaths.empty()) return modified;

    for (size_t i = 0; i + HASH_LEN <= size;) {
        size_t j = HASH_LEN;
        while (j > 0 && isHashChar(data[i + j - 1])) --j;
        if (j > 0) {
            i += j;
            continue;
        }

        auto found = mappedPaths.find(std::string_view(data + i, HASH_LEN));
        if (found == mappedPaths.end()) {
            ++i;
            continue;
        }
        const MappedPath& path = found->second;

        size_t baseLen = HASH_LEN + path.name.size();
        bool named = i + baseLen <= size
            && std::memcmp(data + i + HASH_LEN, path.name.data(), path.name.size()) == 0;
        bool whole = named && i >= STORE_DIR.size()
            && std::memcmp(data + i - STORE_DIR.size(), STORE_DIR.data(), STORE_DIR.size()) == 0;
        if (whole) {
            std::memcpy(data + i - STORE_DIR.size(), path.alias.data(), path.alias.size());
            modified = true;
            i += baseLen;
            continue;
        }

        if (!path.newBase.empty()) {
            bool sameName = named && path.newBase.size() == baseLen;
            std::memcpy(data + i, path.newBase.data(), sameName ? baseLen : HASH_LEN);
            modified = true;
        }
        i += HASH_LEN;
    }
    return modified;
}

// Apply layer 1 to content.  OLD and NEW are of the same length, so binary
// offsets (ELF `.rodata` strings, etc.) stay where they are.
static void applyPathMappings(std::vector<std::byte>& content)
{
    char* data = reinterpret_cast<char*>(content.data());
    rewriteHashes(data, content.size());

    for (const auto& [oldPath, newPath] : otherMappings) {
        std::string_view view(data, content.size());
        for (size_t pos = 0; (pos = view.find(oldPath, pos)) != view.npos; pos += newPath.size())
            std::memcpy(data + pos, newPath.data(), newPath.size());
    }
}

// Check if content is an ELF file
static inline bool isElf(const std::span<const std::byte> content)
{
    if (content.size() < SELFMAG)
        return false;
    return memcmp(content.data(), ELFMAG, SELFMAG) == 0;
}

// Check if content has a shebang (starts with #!)
// Used only to determine if shebang patching should be applied
static inline bool hasShebang(const std::span<const std::byte> content)
{
    if (content.size() < 2)
        return false;
    return std::to_integer<char>(content[0]) == '#' && std::to_integer<char>(content[1]) == '!';
}

// Check if ELF is 32-bit
static inline bool isElf32(const std::span<const std::byte> content)
{
    if (content.size() < EI_CLASS + 1)
        return false;
    return std::to_integer<unsigned char>(content[EI_CLASS]) == ELFCLASS32;
}

// Apply the two-layer mapping to a string.  Layer 1 (pathMappings,
// byte-level, same-length: OLD -> SYMLINK, covers every rewritten closure
// ref, also where OLD and its replacement differ in length, like glibc)
// always applies.  Layer 2 (realPathMappings, structural, any length:
// SYMLINK -> REAL) applies where the string can be resized (scripts, ELF
// sections via patchelf), and takes it on to a direct real-path reference.
// A SYMLINK without a Layer 2 entry stays, and the kernel resolves it at
// runtime.
static std::string applyLayeredRewrite(std::string str)
{
    applyMappings(str, pathMappings);
    applyMappings(str, realPathMappings);
    // What is left of a mapped path is its hash in other company.
    applyMappings(str, renamedPaths);
    rewriteHashes(str.data(), str.size());
    return str;
}

// Put the installation prefix before every `pattern` that does not have it
// yet.  One pass, building the result as it goes.
static std::string addPrefix(const std::string& str, const std::string& pattern)
{
    std::string result;
    result.reserve(str.size() + str.size() / 8);

    size_t from = 0;
    size_t pos;
    while ((pos = str.find(pattern, from)) != std::string::npos) {
        result.append(str, from, pos - from);
        bool alreadyPrefixed = pos >= prefix.length() &&
            str.compare(pos - prefix.length(), prefix.length(), prefix) == 0;
        if (!alreadyPrefixed) {
            result += prefix;
        }
        result += pattern;
        from = pos + pattern.length();
    }
    result.append(str, from, std::string::npos);
    return result;
}

// Translate every path in a text for where it is installed: the two-layer
// rewrite, then the prefix for what is still a raw /nix/store/ path (not
// in either mapping table) and for /nix/var/ and the other caller-supplied
// patterns.
static std::string translatePaths(const std::string& text)
{
    std::string result = applyLayeredRewrite(text);
    if (prefix.empty()) {
        return result;
    }

    result = addPrefix(result, "/nix/store/");
    for (const auto& pattern : addPrefixToPaths) {
        result = addPrefix(result, pattern);
    }
    return result;
}

// Unified store path transformation for STRUCTURAL rewrites (any length).
// Used by: ELF interpreter, RPATH entries, symlinks, shebangs.
// Order: layered rewrite (Layer 1 then Layer 2), then installationDir
// prefix injection for any remaining raw /nix/store/ path prefix (cutoff
// packages, or paths not in the closure).
static std::string transformStorePath(std::string path)
{
    path = applyLayeredRewrite(std::move(path));

    if (path.rfind("/nix/store/", 0) == 0) {
        path.insert(0, prefix);
    }

    return path;
}

// Patch symlink target (takes by value to allow move semantics)
static std::string patchSymlink(std::string target)
{
    return transformStorePath(std::move(target));
}

// The name of a directory entry: a package may keep files under its own
// path, as share/gdb/auto-load/nix/store/<hash><name>/lib does.
static std::string patchName(std::string name)
{
    rewriteHashes(name.data(), name.size());
    return name;
}

// Build new RPATH from old RPATH by transforming each entry
static std::string buildNewRpath(const std::string& oldRpath)
{
    if (oldRpath.empty()) {
        return {};
    }

    std::string newRpath;
    newRpath.reserve(oldRpath.size() + prefix.size() * 4);  // Estimate with prefix additions

    std::string current;

    for (size_t i = 0; i <= oldRpath.size(); ++i) {
        if (i == oldRpath.size() || oldRpath[i] == ':') {
            if (!current.empty()) {
                if (!newRpath.empty()) {
                    newRpath += ':';
                }
                newRpath += transformStorePath(std::move(current));
                current.clear();
            }
        } else {
            current += oldRpath[i];
        }
    }

    return newRpath;
}

// Forward declarations for ELF patching (defined in patchelf.cc)
template<ElfFileParams>
class ElfFile;

// Patch ELF binary content
template<class ElfFileType>
static std::vector<std::byte> patchElfContent(
    const std::span<const std::byte> content,
    [[maybe_unused]] const bool executable)
{
    // Convert span to vector for patchelf (unique_ptr converts to shared_ptr)
    auto fileContents = std::make_unique<std::vector<unsigned char>>(
        reinterpret_cast<const unsigned char*>(content.data()),
        reinterpret_cast<const unsigned char*>(content.data()) + content.size());

    try {
        ElfFileType elfFile(std::move(fileContents));

        // Get current interpreter
        std::string interp;
        try {
            interp = elfFile.getInterpreter();
        } catch (...) {
            // No interpreter (probably a shared library)
            interp.clear();
        }

        // Patch interpreter using unified transformation
        if (!interp.empty()) {
            std::string newInterp = transformStorePath(interp);
            if (newInterp != interp) {
                debug("  interpreter: %s -> %s\n", interp.c_str(), newInterp.c_str());
                elfFile.setInterpreter(newInterp);
            }
        }

        // Patch RPATH/RUNPATH
        try {
            std::string currentRpath = elfFile.getRPath();
            if (!currentRpath.empty()) {
                std::string newRpath = buildNewRpath(currentRpath);
                if (newRpath != currentRpath) {
                    debug("  rpath: %s -> %s\n", currentRpath.c_str(), newRpath.c_str());
                    elfFile.modifyRPath(ElfFileType::rpSet, {}, newRpath);
                }
            }
        } catch (...) {
            // No RPATH section - that's fine
        }

        elfFile.rewriteSections();

        if (auto calls = answerBlockedSyscalls(*elfFile.fileContents))
            debug("  static: %u system calls, %u answered, %u checked, %u left\n",
                  calls->total, calls->answered, calls->checked, calls->left);

        // Convert back to std::byte
        auto bytes = std::as_bytes(std::span(*elfFile.fileContents));
        return std::vector<std::byte>(bytes.begin(), bytes.end());
    } catch (const std::exception& e) {
        debug("  ELF patch failed: %s\n", e.what());
        // Return original content on error
        return std::vector<std::byte>(content.begin(), content.end());
    }
}

// Patch shebang only (fallback when language detection fails)
// Used for files with shebangs that can't be processed by source-highlight
static std::vector<std::byte> patchShebangOnly(const std::span<const std::byte> content)
{
    if (prefix.empty() || !hasShebang(content)) {
        return std::vector<std::byte>(content.begin(), content.end());
    }

    std::string str(reinterpret_cast<const char*>(content.data()), content.size());

    // Find end of shebang line
    size_t shebangEnd = str.find('\n');
    if (shebangEnd == std::string::npos) shebangEnd = str.size();

    std::string shebang = str.substr(0, shebangEnd);

    // Only patch if shebang contains /nix/store
    if (shebang.find("/nix/store/") == std::string::npos) {
        return {content.begin(), content.end()};
    }

    // The two-layer rewrite, then the prefix for what is still a raw
    // /nix/store/ path.  Shebang text may change length, so both are safe.
    std::string newShebang = addPrefix(applyLayeredRewrite(shebang), "/nix/store/");

    if (newShebang != shebang) {
        debug("  shebang (fallback): %s -> %s\n", shebang.c_str(), newShebang.c_str());
        str.replace(0, shebangEnd, newShebang);
        std::vector<std::byte> result(str.size());
        std::memcpy(result.data(), str.data(), str.size());
        return result;
    }
    return {content.begin(), content.end()};
}

// Patch a script: every path in it, wherever it stands.
//
// This used to go through source-highlight to reach string literals and
// comments only.  It was handed the file as a single line, though, and so
// the first "#" (the shebang, as a rule) made everything after it one
// comment: every path of an ordinary script was translated anyway.  A file
// without an early "#" was really tokenised, each token by a search to the
// end of the file: 25 seconds for 80 kB, quadratic from there.  Translating
// the whole text gives the ordinary script the same bytes in one pass.
static std::vector<std::byte> patchSource(const std::span<const std::byte> content)
{
    if (prefix.empty()) {
        return std::vector<std::byte>(content.begin(), content.end());
    }

    std::string str(reinterpret_cast<const char*>(content.data()), content.size());
    std::string patched = translatePaths(str);

    if (patched != str) {
        std::vector<std::byte> result(patched.size());
        std::memcpy(result.data(), patched.data(), patched.size());
        return result;
    }
    return {content.begin(), content.end()};
}

// Main content patcher
// The path parameter is the relative path within the NAR (e.g., "bin/bash", "share/nix/nix.sh")
static std::vector<std::byte> patchContent(
    const std::span<const std::byte> content,
    const bool executable,
    const std::string& path)
{
    // Extract filename from path
    std::string filename;
    size_t lastSlash = path.rfind('/');
    filename = (lastSlash != std::string::npos) ? path.substr(lastSlash + 1) : path;

    // === ELF FILES ===
    if (isElf(content)) {
        debug("  patching ELF %s (%zu bytes)\n", path.c_str(), content.size());
        auto result = isElf32(content)
            ? patchElfContent<ElfFile<Elf32_Ehdr, Elf32_Phdr, Elf32_Shdr, Elf32_Nhdr, Elf32_Addr, Elf32_Off, Elf32_Dyn, Elf32_Sym, Elf32_Versym, Elf32_Verdef, Elf32_Verdaux, Elf32_Verneed, Elf32_Vernaux, Elf32_Rel, Elf32_Rela, 32>>(content, executable)
            : patchElfContent<ElfFile<Elf64_Ehdr, Elf64_Phdr, Elf64_Shdr, Elf64_Nhdr, Elf64_Addr, Elf64_Off, Elf64_Dyn, Elf64_Sym, Elf64_Versym, Elf64_Verdef, Elf64_Verdaux, Elf64_Verneed, Elf64_Vernaux, Elf64_Rel, Elf64_Rela, 64>>(content, executable);
        applyPathMappings(result);
        return result;
    }

    // === SKIP NON-PATCHABLE EXTENSIONS ===
    if (shouldSkipByExtension(filename)) {
        debug("  skipping %s (non-patchable extension)\n", path.c_str());
        auto result = std::vector<std::byte>(content.begin(), content.end());
        applyPathMappings(result);
        return result;
    }

    // === LANGUAGE DETECTION ===
    std::string str(reinterpret_cast<const char*>(content.data()), content.size());
    std::string langFile = detectLanguageFromFile(filename, str);

    // === SCRIPT PATCHING (every path, the shebang's among them) ===
    std::vector<std::byte> result;
    if (!langFile.empty() && patchableLangFiles.count(langFile)) {
        debug("  patching source %s (%zu bytes, lang=%s)\n",
              path.c_str(), content.size(), langFile.c_str());
        result = patchSource(content);
    } else if (hasShebang(content)) {
        // Fallback: patch shebang only when language detection fails
        // This handles scripts with unusual interpreters (e.g., ld.so)
        debug("  patching shebang-only %s (%zu bytes)\n", path.c_str(), content.size());
        result = patchShebangOnly(content);
    } else {
        if (!langFile.empty()) {
            debug("  skipping %s (lang=%s not in whitelist)\n", path.c_str(), langFile.c_str());
        }
        result = std::vector<std::byte>(content.begin(), content.end());
    }

    applyPathMappings(result);
    return result;
}

static void showHelp(const char* progName)
{
    std::cerr << "Usage: " << progName << " [OPTIONS]\n"
              << "\n"
              << "Patch NAR stream for Android compatibility.\n"
              << "Reads NAR from stdin, writes patched NAR to stdout.\n"
              << "\n"
              << "Compile-time settings:\n"
              << "  prefix:              " << prefix << "\n"
              << "  source-highlight:    " << sourceHighlightDataDir << "\n"
              << "  add-prefix-to:       /nix/var/ (default)\n"
              << "  patchable-langs:     sh.lang, zsh.lang (default)\n"
              << "\n"
              << "Options:\n"
              << "  --mappings FILE      Layer 1 (byte-level) mappings — applied to all\n"
              << "                       NAR content including ELF .rodata.  Format:\n"
              << "                       OLD NEW per line; OLD and NEW must have equal\n"
              << "                       full-path length (safe for byte substitution).\n"
              << "                       Where only the hash of a store path OLD stands,\n"
              << "                       it becomes the hash of the path NEW leads to.\n"
              << "  --real-mappings FILE Layer 2 (structural) mappings — applied after\n"
              << "                       Layer 1 on ELF interp/RPATH, NAR symlink targets,\n"
              << "                       scripts, and shebangs.  Any length OK.\n"
              << "                       Typically maps SYMLINK -> REAL to skip a runtime\n"
              << "                       symlink hop for length-preservable references.\n"
              << "  --self-mapping MAP   Self-reference (populates only Layer 1; format:\n"
              << "                       \"OLD_PATH NEW_PATH\")\n"
              << "  --add-prefix-to PATH Additional path pattern to prefix in scripts\n"
              << "  --add-lang LANG      Additional language to patch like a shell script\n"
              << "                       (e.g., python.lang, json.lang)\n"
              << "  --debug              Enable debug output\n"
              << "  --help               Show this help\n";
}

int main(int argc, char** argv)
{
    static struct option longOptions[] = {
        {"mappings",                 required_argument, nullptr, 'm'},
        {"real-mappings",            required_argument, nullptr, 'M'},
        {"self-mapping",             required_argument, nullptr, 's'},
        {"add-prefix-to",            required_argument, nullptr, 'A'},
        {"add-lang",                 required_argument, nullptr, 'L'},
        {"debug",                    no_argument,       nullptr, 'd'},
        {"help",                     no_argument,       nullptr, 'h'},
        {nullptr,                    0,                 nullptr, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "m:M:s:A:L:dh", longOptions, nullptr)) != -1) {
        switch (opt) {
        case 'm':
            loadMappings(optarg);
            break;
        case 'M':
            loadRealMappings(optarg);
            break;
        case 's': {
            // Parse "OLD_PATH NEW_PATH" format.  Self-ref only appears in
            // byte-level substitution contexts (Layer 1 catches it before
            // any Layer 2 pass would see the OLD side).
            std::string arg = optarg;
            size_t space = arg.find(' ');
            if (space != std::string::npos) {
                std::string oldPath = arg.substr(0, space);
                std::string newPath = arg.substr(space + 1);
                addMapping(oldPath, newPath);
                debug("patchnar: self-mapping: %s -> %s\n", oldPath.c_str(), newPath.c_str());
            } else {
                std::cerr << "patchnar: error: --self-mapping requires \"OLD_PATH NEW_PATH\" format\n";
                return 1;
            }
            break;
        }
        case 'A':
            addPrefixToPaths.push_back(optarg);
            break;
        case 'L':
            patchableLangFiles.insert(optarg);
            break;
        case 'd':
            debugMode = true;
            break;
        case 'h':
            showHelp(argv[0]);
            return 0;
        default:
            showHelp(argv[0]);
            return 1;
        }
    }

    indexMappings();

    debug("patchnar: prefix=%s\n", prefix.c_str());
    debug("patchnar: source-highlight-data-dir=%s\n", sourceHighlightDataDir.c_str());
    for (const auto& path : addPrefixToPaths) {
        debug("patchnar: add-prefix-to=%s\n", path.c_str());
    }
    for (const auto& lang : patchableLangFiles) {
        debug("patchnar: patchable-lang=%s\n", lang.c_str());
    }

    try {
        // Set stdin/stdout to binary mode
        std::ios_base::sync_with_stdio(false);

        nar::NarProcessor processor(std::cin, std::cout);
        processor.setContentPatcher(patchContent);
        processor.setSymlinkPatcher(patchSymlink);
        processor.setNamePatcher(patchName);
        processor.process();

        return 0;
    } catch (const std::exception& e) {
        std::cerr << "patchnar: " << e.what() << "\n";
        return 1;
    }
}
