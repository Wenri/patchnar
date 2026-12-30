/* Static programs answer the system calls that Android blocks by themselves.

   Android kills an app's process for a system call that its filter for apps
   does not let through.  The Android glibc answers those calls in a SIGSYS
   handler.  A static program brings its own libc and has no such handler,
   and one would not be enough: libcs make some of these calls with all
   signals blocked (glibc's set_robust_list in every new thread and child
   process, musl's setgid), and then the kernel kills without asking a
   handler.  So the code of the program is changed.

   A system call is one instruction, "svc #0", with the number in x8.

   - If the number is loaded right before it and is a blocked one, the svc is
     replaced by the answer: "mov x0, #0" or "mov x0, #-ENOSYS".

   - If the number is not certain, the instruction before the svc is replaced
     by a jump to a detour.  That executes the instruction, looks the number
     up, and returns to the svc or, with the answer in x0, behind it.

   The svc itself stays where it is because programs know its address: the
   libcs (pthread_cancel) and QEMU (signals of the guest) check whether a
   signal hit a thread just there.

   The detours are a segment of their own at the end of the file.  */

#include "android_syscalls.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>

#include "elf.h"

namespace {

/* The answers to the system calls.  An odd one stands for a real call. */
constexpr int8_t
    success = 0,
    notImplemented = -38, /* -ENOSYS */
    askKernel = 1,
    callAccept4 = 3;

/* What Android 12 lets through on arm64, from the lists its filter is made
   of (bionic's libc/SYSCALLS.TXT and SECCOMP_*.TXT).  Later versions, up to
   17, let through the same and a few more, which programs have to do without
   on an older kernel as well. */
constexpr struct { uint16_t first, last; } allowed[] = {
    {0, 17}, {19, 38}, {41, 41}, {43, 50}, {52, 57}, {59, 88}, {90, 98},
    {101, 103}, {107, 111}, {113, 115}, {117, 141}, {147, 148}, {150, 150},
    {153, 158}, {160, 160}, {163, 169}, {172, 179}, {198, 201}, {203, 216},
    {220, 223}, {226, 233}, {240, 243}, {260, 261}, {267, 271}, {274, 279},
    {281, 287}, {291, 291}, {424, 424}, {434, 434}, {438, 438}, {440, 440},
};

/* The number of answers is a power of two, see the detour. */
constexpr auto answers = [] {
    std::array<int8_t, 512> a;
    a.fill(notImplemented);
    for (auto [first, last] : allowed)
        std::fill(a.begin() + first, a.begin() + last + 1, askKernel);
    /* setregid, setgid, setreuid, setuid, setresgid, setfsuid, setfsgid and
       setgroups: an app has one user and group, and keeps them. */
    for (int nr : {143, 144, 145, 146, 149, 151, 152, 159})
        a[nr] = success;
    a[202] = callAccept4; /* accept */
    return a;
}();

constexpr uint32_t svc = 0xd4000001;

/* mov x0, #value */
constexpr uint32_t movX0(int8_t value)
{
    return value < 0 ? 0x92800000 | uint32_t(~value) << 5 : 0xd2800000 | uint32_t(value) << 5;
}

/* A part of the file that holds instructions. */
struct Code
{
    uint64_t address;
    size_t offset, count;
    std::vector<bool> isTarget; /* of a jump */
};

constexpr int64_t signExtend(uint32_t value, int bits)
{
    return int64_t(uint64_t(value) << (64 - bits)) >> (64 - bits);
}

/* b, bl, b.cond, cbz, cbnz, tbz, tbnz: how many instructions they jump. */
constexpr std::optional<int64_t> jumpDistance(uint32_t insn)
{
    if ((insn & 0x7c000000) == 0x14000000) return signExtend(insn & 0x3ffffff, 26);
    if ((insn & 0xfe000000) == 0x54000000 || (insn & 0x7e000000) == 0x34000000)
        return signExtend(insn >> 5 & 0x7ffff, 19);
    if ((insn & 0x7e000000) == 0x36000000) return signExtend(insn >> 5 & 0x3fff, 14);
    return {};
}

/* Does the instruction do the same at another address?  Not if it is a jump,
   a system instruction, adr, adrp, a load relative to its own address, or no
   instruction at all. */
constexpr bool isMovable(uint32_t insn)
{
    return !jumpDistance(insn)
        && (insn & 0xfc000000) != 0xd4000000
        && (insn & 0x1f000000) != 0x10000000
        && (insn & 0x3b000000) != 0x18000000
        && (insn & 0xffff0000) != 0;
}

/* Can x8 have another value after this instruction?  Every one that has an 8
   where the number of a register can stand is taken for one that changes it. */
constexpr bool mayChangeX8(uint32_t insn)
{
    for (int field : {0, 5, 10, 16})
        if ((insn >> field & 0x1f) == 8) return true;
    return (insn & 0x7c000000) == 0x14000000      /* b, bl */
        || (insn & 0xfd000000) == 0xd4000000      /* svc, brk, br, blr, ret */
        || (insn & 0xff000000) == 0xd7000000;     /* the same, authenticated */
}

class Program
{
    std::vector<unsigned char> & file;
    std::vector<Elf64_Phdr> phdrs;

public:

    explicit Program(std::vector<unsigned char> & file) : file(file)
    {
        for (size_t i = 0; i < header().e_phnum; i++)
            phdrs.push_back(read<Elf64_Phdr>(header().e_phoff + i * sizeof(Elf64_Phdr)));
    }

    template<class T>
    [[nodiscard]] T read(size_t offset) const
    {
        T value;
        if (offset > file.size() || file.size() - offset < sizeof value)
            throw std::runtime_error("the ELF file is truncated");
        std::memcpy(&value, file.data() + offset, sizeof value);
        return value;
    }

    template<class T>
    void write(size_t offset, const T & value)
    {
        std::memcpy(file.data() + offset, &value, sizeof value);
    }

    [[nodiscard]] Elf64_Ehdr header() const { return read<Elf64_Ehdr>(0); }

    /* Does it bring its own libc, and so never see the Android glibc? */
    [[nodiscard]] bool isStatic() const
    {
        bool executable = header().e_type == ET_EXEC;
        for (auto & phdr : phdrs) {
            if (phdr.p_type == PT_INTERP) return false;
            /* A separate debug file has the entry, but not what it is about. */
            if (phdr.p_type == PT_DYNAMIC && header().e_type == ET_DYN
                && phdr.p_offset <= file.size() && phdr.p_filesz <= file.size() - phdr.p_offset)
                for (size_t i = 0; i < phdr.p_filesz / sizeof(Elf64_Dyn); i++) {
                    auto dyn = read<Elf64_Dyn>(phdr.p_offset + i * sizeof(Elf64_Dyn));
                    if (dyn.d_tag == DT_NULL) break;
                    if (dyn.d_tag == DT_FLAGS_1) executable = dyn.d_un.d_val & DF_1_PIE;
                }
        }
        return executable;
    }

    /* The executable sections, or without a section table, the segments. */
    [[nodiscard]] std::vector<Code> code() const
    {
        std::vector<Code> result;
        auto add = [&] (uint64_t address, uint64_t offset, uint64_t size) {
            if (offset > file.size() || file.size() - offset < size || offset % 4)
                throw std::runtime_error("the code is not in the file");
            result.push_back({address, offset, size / 4, std::vector<bool>(size / 4)});
        };
        auto ehdr = header();
        for (size_t i = 0; i < ehdr.e_shnum; i++) {
            auto shdr = read<Elf64_Shdr>(ehdr.e_shoff + i * sizeof(Elf64_Shdr));
            if (shdr.sh_type == SHT_PROGBITS && shdr.sh_flags & SHF_EXECINSTR)
                add(shdr.sh_addr, shdr.sh_offset, shdr.sh_size);
        }
        if (!ehdr.e_shnum)
            for (auto & phdr : phdrs)
                if (phdr.p_type == PT_LOAD && phdr.p_flags & PF_X)
                    add(phdr.p_vaddr, phdr.p_offset, phdr.p_filesz);

        for (auto & from : result)
            for (size_t i = 0; i < from.count; i++)
                if (auto distance = jumpDistance(insn(from, i)))
                    for (auto & to : result) {
                        uint64_t n = (from.address + (i + *distance) * 4 - to.address) / 4;
                        if (n < to.count) to.isTarget[n] = true;
                    }
        return result;
    }

    [[nodiscard]] uint32_t insn(const Code & code, size_t i) const
    {
        return read<uint32_t>(code.offset + i * 4);
    }

    void setInsn(const Code & code, size_t i, uint32_t insn)
    {
        write(code.offset + i * 4, insn);
    }

    /* The number of the system call at I, if it is certain. */
    [[nodiscard]] std::optional<size_t> number(const Code & code, size_t i) const
    {
        for (size_t end = i - std::min<size_t>(i, 24); i > end && !code.isTarget[i]; ) {
            auto before = insn(code, --i);
            if ((before & 0x7fe0001f) == 0x52800008) return before >> 5 & 0xffff; /* mov x8, #nr */
            if (mayChangeX8(before)) break;
        }
        return {};
    }

    /* Room for the segment of the detours: where it will be, and the entry
       of the program header that it takes from one the program can do
       without.  The table has no room for one more, and it had better not
       move: a kernel without 0da1d5002745 (Linux 5.18, and later ones of the
       stable series) tells a program a wrong address then. */
    struct Room { size_t entry; uint64_t address, offset; };

    [[nodiscard]] std::optional<Room> findRoom() const
    {
        /* musl makes nothing of RELRO in a static program, and glibc's have a
           note.  The entry for the stack is the last choice: without it a
           kernel before 5.8 makes all memory that is readable executable, and
           Android does not let an app have that for every file.  musl also
           takes the size of its threads' stacks from it. */
        auto isSpare = [] (const Elf64_Phdr & phdr, uint32_t type) {
            return phdr.p_type == type
                && (type != PT_GNU_STACK || (!phdr.p_memsz && !(phdr.p_flags & PF_X)));
        };
        constexpr uint64_t page = 0x10000;
        uint64_t end = 0, offset = (file.size() + 15) & ~uint64_t(15);
        for (auto & phdr : phdrs)
            if (phdr.p_type == PT_LOAD) end = std::max(end, phdr.p_vaddr + phdr.p_memsz);
        for (uint32_t type : {PT_NULL, PT_NOTE, PT_GNU_RELRO, PT_GNU_STACK})
            for (size_t i = phdrs.size(); i-- > 0; )
                if (isSpare(phdrs[i], type))
                    return Room{i, ((end + page - 1) & ~(page - 1)) + offset % page, offset};
        return {};
    }

    void addSegment(const Room & room, const std::vector<uint32_t> & contents)
    {
        size_t size = contents.size() * 4;
        file.resize(room.offset);
        file.insert(file.end(), (const unsigned char *) contents.data(), (const unsigned char *) contents.data() + size);

        /* The segments have to be in the order of their addresses. */
        phdrs.erase(phdrs.begin() + room.entry);
        auto last = std::find_if(phdrs.rbegin(), phdrs.rend(), [] (auto & phdr) { return phdr.p_type == PT_LOAD; });
        phdrs.insert(last.base(), Elf64_Phdr {
            .p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_offset = room.offset,
            .p_vaddr = room.address, .p_paddr = room.address,
            .p_filesz = size, .p_memsz = size, .p_align = 0x10000 });
        for (size_t i = 0; i < phdrs.size(); i++)
            write(header().e_phoff + i * sizeof(Elf64_Phdr), phdrs[i]);
    }
};

/* The segment of the detours: the answers, and the code behind them. */
class Detours
{
    const uint64_t address;
    std::vector<uint32_t> words;

    [[nodiscard]] uint64_t here() const { return address + words.size() * 4; }

    void add(std::initializer_list<uint32_t> insns) { words.insert(words.end(), insns); }

    void jumpTo(uint64_t target) { add({jump(here(), target)}); }

    /* What accept is: accept4 without flags. */
    void addAccept4(uint64_t behind)
    {
        add({0xa9be23e3,    /* stp   x3, x8, [sp, #-32]! */
             0xd2800003,    /* mov   x3, #0 */
             0xd2801e48,    /* mov   x8, #242 */
             svc,
             0xa8c223e3});  /* ldp   x3, x8, [sp], #32 */
        jumpTo(behind);
    }

public:

    explicit Detours(uint64_t address) : address(address), words(answers.size() / 4)
    {
        std::memcpy(words.data(), answers.data(), answers.size());
    }

    static uint32_t jump(uint64_t from, uint64_t to)
    {
        return 0x14000000 | (int64_t(to - from) >> 2 & 0x3ffffff);
    }

    [[nodiscard]] bool isEmpty() const { return words.size() * 4 == answers.size(); }
    [[nodiscard]] const std::vector<uint32_t> & contents() const { return words; }

    /* Can a jump from the program reach the next detour, one lead back, and
       the detour reach its table? */
    [[nodiscard]] bool isInReach(uint64_t from) const
    {
        return here() + 256 - from < 1 << 27 && words.size() < 1 << 17;
    }

    /* For an accept: a jump to this takes the place of the svc. */
    uint64_t accept(uint64_t address)
    {
        uint64_t start = here();
        addAccept4(address + 4);
        return start;
    }

    /* For a system call whose number is not certain: a jump to this takes the
       place of BEFORE, the instruction before the svc.  Nothing but x0 may
       change, since compilers know that the kernel leaves the other registers
       and the flags alone, and neither may the 16 bytes below the stack, where
       Go keeps a frame pointer.  The -1 with which some programs ask for a
       call that does not exist comes out as 511, which does not either. */
    uint64_t check(uint32_t before, uint64_t address)
    {
        uint64_t start = here();
        add({before,
             0xa9be47f0});                                  /* stp   x16, x17, [sp, #-32]! */
        int64_t table = this->address - here();
        add({uint32_t(0x10000010 | (table >> 2 & 0x7ffff) << 5), /* adr  x16, answers */
             0x92402111,                                    /* and   x17, x8, #511 */
             0x38b16a11,                                    /* ldrsb x17, [x16, x17] */
             0x36000091,                                    /* tbz   x17, #0, 1f */
             0x370800d1,                                    /* tbnz  x17, #1, 2f */
             0xa8c247f0});                                  /* ldp   x16, x17, [sp], #32 */
        jumpTo(address);
        add({0xaa1103e0,                                    /* 1: mov x0, x17 */
             0xa8c247f0});                                  /* ldp   x16, x17, [sp], #32 */
        jumpTo(address + 4);
        add({0xa8c247f0});                                  /* 2: ldp x16, x17, [sp], #32 */
        addAccept4(address + 4);
        return start;
    }
};

} // namespace

std::optional<AndroidSyscalls> answerBlockedSyscalls(std::vector<unsigned char> & elf)
{
    if (elf.size() < sizeof(Elf64_Ehdr)
        || std::memcmp(elf.data(), ELFMAG, SELFMAG) != 0
        || elf[EI_CLASS] != ELFCLASS64 || elf[EI_DATA] != ELFDATA2LSB)
        return {};
    Program program(elf);
    if (program.header().e_machine != EM_AARCH64 || !program.isStatic())
        return {};

    AndroidSyscalls result;
    auto room = program.findRoom();
    Detours detours(room ? room->address : 0);

    for (auto & code : program.code())
        for (size_t i = 0; i < code.count; i++) {
            if (program.insn(code, i) != svc) continue;
            result.total++;

            uint64_t address = code.address + i * 4;
            bool canDetour = room && detours.isInReach(address);
            auto number = program.number(code, i);
            auto answer = number && *number < answers.size() ? answers[*number] : askKernel;

            if (!number && canDetour && i && isMovable(program.insn(code, i - 1))) {
                uint64_t detour = detours.check(program.insn(code, i - 1), address);
                program.setInsn(code, i - 1, Detours::jump(address - 4, detour));
                result.checked++;
            } else if (answer == callAccept4 && canDetour) {
                program.setInsn(code, i, Detours::jump(address, detours.accept(address)));
                result.checked++;
            } else if (!number || answer == callAccept4) {
                result.left++;
            } else if (answer != askKernel) {
                program.setInsn(code, i, movX0(answer));
                result.answered++;
            }
        }

    if (!detours.isEmpty())
        program.addSegment(*room, detours.contents());
    return result;
}
