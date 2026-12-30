#ifndef ANDROID_SYSCALLS_H
#define ANDROID_SYSCALLS_H

#include <optional>
#include <vector>

/* What answerBlockedSyscalls() did with the system calls of a program. */
struct AndroidSyscalls
{
    unsigned total = 0;    /* "svc" instructions */
    unsigned answered = 0; /* replaced by their answer */
    unsigned checked = 0;  /* given a detour, which looks at the number */
    unsigned left = 0;     /* unknown number, but no detour possible */
};

/* Let a static program for arm64 answer by itself the system calls that
   Android blocks.  Any other file is left as it is, and gives no result.
   Has to be the last change to the file. */
std::optional<AndroidSyscalls> answerBlockedSyscalls(std::vector<unsigned char> & elf);

#endif
