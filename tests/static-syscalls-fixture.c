/* A static program without a libc that makes system calls Android blocks, for
   test-static-syscalls.sh.  It passes only after patchelf --android-syscalls:
   Android kills it otherwise, and another kernel does what it asks for.  */

#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>

#undef errno

/* unclear: the number comes from an argument, as in every libc's syscall().  */
long unclear (long a, long b, long c, long d, long e, long f, long nr);
extern const char unclear_svc[] __attribute__ ((visibility ("hidden")));

/* All registers before (in) and after (out) a system call: x0 to x30, the
   flags, and the two words below the stack.  */
struct state { uint64_t x[31], nzcv, below[2]; };
void with_state (const struct state *in, struct state *out);

long robust_list (void), set_gid (long gid), own_pid (void);
long two_paths (long robust);
/* accept with its number right before it; returns what it finds in x3.  */
long direct_accept (int fd, void *addr, void *len, long x3, long *result);

asm (".text\n"
     "unclear:	mov x8, x6\n"
     "unclear_svc:	svc #0\n"
     "	ret\n"

     "with_state:\n"
     "	stp x29, x30, [sp, #-112]!\n"
     "	stp x19, x20, [sp, #16]\n"
     "	stp x21, x22, [sp, #32]\n"
     "	stp x23, x24, [sp, #48]\n"
     "	stp x25, x26, [sp, #64]\n"
     "	stp x27, x28, [sp, #80]\n"
     "	str x1, [sp, #96]\n"
     "	sub sp, sp, #256\n"
     "	ldp x1, x2, [x0, #256]\n"
     "	stp x1, x2, [sp, #-16]\n"
     "	ldr x1, [x0, #248]\n"
     "	msr nzcv, x1\n"
     "	ldp x2, x3, [x0, #16]\n"
     "	ldp x4, x5, [x0, #32]\n"
     "	ldp x6, x7, [x0, #48]\n"
     "	ldp x8, x9, [x0, #64]\n"
     "	ldp x10, x11, [x0, #80]\n"
     "	ldp x12, x13, [x0, #96]\n"
     "	ldp x14, x15, [x0, #112]\n"
     "	ldp x16, x17, [x0, #128]\n"
     "	ldp x18, x19, [x0, #144]\n"
     "	ldp x20, x21, [x0, #160]\n"
     "	ldp x22, x23, [x0, #176]\n"
     "	ldp x24, x25, [x0, #192]\n"
     "	ldp x26, x27, [x0, #208]\n"
     "	ldp x28, x29, [x0, #224]\n"
     "	ldr x30, [x0, #240]\n"
     "	ldp x0, x1, [x0]\n"
     "	svc #0\n"
     "	stp x0, x1, [sp]\n"
     "	ldr x0, [sp, #352]\n"
     "	str x30, [x0, #240]\n"
     "	ldp x1, x30, [sp, #-16]\n"
     "	stp x1, x30, [x0, #256]\n"
     "	mrs x1, nzcv\n"
     "	str x1, [x0, #248]\n"
     "	ldp x1, x30, [sp]\n"
     "	stp x1, x30, [x0]\n"
     "	stp x2, x3, [x0, #16]\n"
     "	stp x4, x5, [x0, #32]\n"
     "	stp x6, x7, [x0, #48]\n"
     "	stp x8, x9, [x0, #64]\n"
     "	stp x10, x11, [x0, #80]\n"
     "	stp x12, x13, [x0, #96]\n"
     "	stp x14, x15, [x0, #112]\n"
     "	stp x16, x17, [x0, #128]\n"
     "	stp x18, x19, [x0, #144]\n"
     "	stp x20, x21, [x0, #160]\n"
     "	stp x22, x23, [x0, #176]\n"
     "	stp x24, x25, [x0, #192]\n"
     "	stp x26, x27, [x0, #208]\n"
     "	stp x28, x29, [x0, #224]\n"
     "	add sp, sp, #256\n"
     "	ldp x19, x20, [sp, #16]\n"
     "	ldp x21, x22, [sp, #32]\n"
     "	ldp x23, x24, [sp, #48]\n"
     "	ldp x25, x26, [sp, #64]\n"
     "	ldp x27, x28, [sp, #80]\n"
     "	ldp x29, x30, [sp], #112\n"
     "	ret\n"

     "robust_list:	mov x8, #99\n"
     "	mov x0, #0\n"
     "	mov x1, #24\n"
     "	svc #0\n"
     "	ret\n"

     "set_gid:	mov x8, #144\n"
     "	svc #0\n"
     "	ret\n"

     "own_pid:	mov x8, #172\n"
     "	svc #0\n"
     "	ret\n"

     /* What stands right before the svc is not always the number.  */
     "two_paths:	cbz x0, 1f\n"
     "	mov x8, #99\n"
     "	b 2f\n"
     "1:	mov x8, #172\n"
     "2:	mov x1, #24\n"
     "	svc #0\n"
     "	ret\n"

     "direct_accept:	mov x8, #202\n"
     "	svc #0\n"
     "	str x0, [x4]\n"
     "	mov x0, x3\n"
     "	ret\n"

     ".globl _start\n"
     "_start:	bl run\n"
     "	mov x8, #94\n"
     "	svc #0\n");

#define call(nr, a, b, c, d) \
  unclear ((long) (a), (long) (b), (long) (c), (long) (d), 0, 0, nr)

static int failed;

static void
check (const char *what, int ok)
{
  char line[80];
  int n = 0;
  while (what[n] != 0)
    line[n] = what[n], n++;
  for (const char *s = ok ? ": ok\n" : ": WRONG\n"; *s != 0; s++)
    line[n++] = *s;
  call (SYS_write, 1, line, n, 0);
  failed |= !ok;
}

/* Does the call NR leave everything but its result as it was?  */
static int
preserves (long nr, long a, long b, long c, uint64_t *result)
{
  struct state in, out;
  for (int i = 0; i < 31; i++)
    in.x[i] = 0x0101010101010101 * (i + 1);
  in.x[0] = a, in.x[1] = b, in.x[2] = c, in.x[8] = nr;
  in.nzcv = 0xa0000000;
  in.below[0] = 0x1122334455667788, in.below[1] = 0x99aabbccddeeff00;
  with_state (&in, &out);
  *result = out.x[0];
  int same = out.nzcv == in.nzcv && out.below[0] == in.below[0]
	     && out.below[1] == in.below[1];
  for (int i = 1; i < 31; i++)
    same &= out.x[i] == in.x[i];
  return same;
}

/* For an entry of the program header that protects it.  */
__attribute__ ((used, section (".data.rel.ro"))) static int relro = 1;

static volatile uint64_t interrupted;

static void
on_alarm (int sig, siginfo_t *info, void *context)
{
  (void) sig, (void) info;
  interrupted = ((ucontext_t *) context)->uc_mcontext.pc;
}

static int
listening (struct sockaddr_in *addr)
{
  long len = sizeof *addr;
  addr->sin_family = AF_INET;
  addr->sin_port = 0;
  addr->sin_addr.s_addr = 0x0100007f;
  int fd = call (SYS_socket, AF_INET, SOCK_STREAM, 0, 0);
  call (SYS_bind, fd, addr, sizeof *addr, 0);
  call (SYS_listen, fd, 4, 0, 0);
  call (SYS_getsockname, fd, addr, &len, 0);
  return fd;
}

static int
connected (const struct sockaddr_in *addr)
{
  int fd = call (SYS_socket, AF_INET, SOCK_STREAM, 0, 0);
  return call (SYS_connect, fd, addr, sizeof *addr, 0) == 0;
}

__attribute__ ((used)) static int
run (void)
{
  uint64_t r;
  long pid = own_pid ();

  check ("number right before, not implemented", robust_list () == -ENOSYS);
  check ("number right before, nothing to do", set_gid (12345) == 0);
  check ("number right before, allowed", pid > 0);

  check ("unclear, allowed", preserves (SYS_getpid, 1, 2, 3, &r) && (long) r == pid);
  check ("unclear, not implemented",
	 preserves (SYS_set_robust_list, 0, 24, 3, &r) && (long) r == -ENOSYS);
  check ("unclear, nothing to do",
	 preserves (SYS_setgid, 12345, 2, 3, &r) && r == 0);
  check ("unclear, no such call", preserves (-1, 1, 2, 3, &r) && (long) r == -ENOSYS);
  check ("two paths, not implemented", two_paths (1) == -ENOSYS);
  check ("two paths, allowed", two_paths (0) == pid);

  struct sockaddr_in addr;
  long fd = listening (&addr), result;
  check ("accept, unclear", connected (&addr)
	 && preserves (SYS_accept, fd, 0, 0, &r) && (long) r > fd);
  check ("accept, number right before", connected (&addr)
	 && direct_accept (fd, 0, 0, 0x5a5a5a5a5a5a, &result) == 0x5a5a5a5a5a5a
	 && result > fd);

  /* Where does a signal find a call that waits?  With SA_RESTART it is made
     again afterwards, so without.  */
  struct { void *handler; unsigned long flags; void *restorer; uint64_t mask; }
    action = { .flags = SA_SIGINFO };
  struct itimerval timer = { { 0, 0 }, { 0, 50000 } };
  int pipe[2];
  action.handler = on_alarm; /* Nobody relocates a constant.  */
  call (SYS_pipe2, pipe, 0, 0, 0);
  call (SYS_rt_sigaction, SIGALRM, &action, 0, 8);
  call (SYS_setitimer, 0, &timer, 0, 0);
  check ("a call that waits is interrupted",
	 call (SYS_read, pipe[0], &r, 1, 0) == -EINTR);
  check ("and is where it was", interrupted == (uint64_t) unclear_svc + 4);
  return failed;
}
