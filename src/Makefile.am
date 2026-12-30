AM_CXXFLAGS = -Wall -Wextra -Wcast-qual -std=c++23 -D_FILE_OFFSET_BITS=64

if WITH_ASAN
AM_CXXFLAGS += -fsanitize=address -fsanitize-address-use-after-scope
endif

if WITH_UBSAN
AM_CXXFLAGS += -fsanitize=undefined
endif

SAN_FLAGS = -fno-optimize-sibling-calls -fno-omit-frame-pointer
if WITH_ASAN
AM_CXXFLAGS += $(SAN_FLAGS)
else
if WITH_UBSAN
AM_CXXFLAGS += $(SAN_FLAGS)
endif
endif

bin_PROGRAMS = patchnar patchelf bun_graph

# patchnar uses patchelf as library (PATCHELF_AS_LIBRARY excludes main)
# Links against source-highlight for language detection
patchnar_SOURCES = patchnar.cc nar.cc nar.h patchelf.cc android_syscalls.cc android_syscalls.h elf.h patchelf.h source_patcher.cc source_patcher.h
patchnar_CXXFLAGS = $(AM_CXXFLAGS) -DPATCHELF_AS_LIBRARY $(SOURCE_HIGHLIGHT_CFLAGS)
patchnar_LDADD = $(SOURCE_HIGHLIGHT_LIBS)

# patchelf - standalone ELF binary patcher
patchelf_SOURCES = patchelf.cc android_syscalls.cc android_syscalls.h elf.h patchelf.h
patchelf_CXXFLAGS = $(AM_CXXFLAGS)

# bun_graph - Parse Bun --compile ELF standalone module graph
# Uses patchelf as library + source_patcher for JS string patching
bun_graph_SOURCES = bun_graph.cc patchelf.cc android_syscalls.cc android_syscalls.h elf.h patchelf.h source_patcher.cc source_patcher.h
bun_graph_CXXFLAGS = $(AM_CXXFLAGS) -DPATCHELF_AS_LIBRARY $(SOURCE_HIGHLIGHT_CFLAGS)
bun_graph_LDADD = $(SOURCE_HIGHLIGHT_LIBS)
