/* Force a real pipe(2) syscall.
 *
 * GCC treats pipe() as a builtin. When the results are not used in a way it
 * can prove necessary, it deletes the call entirely, which silently breaks
 * every shell pipeline. An assembly wrapper it cannot analyse stops that.
 *
 * pipe2() is used so the fds are returned even on systems without the
 * legacy pipe() syscall. The syscall numbers are supplied per-architecture;
 * on any architecture we do not know we fall back to calling the libc
 * wrapper through a volatile pointer, which the compiler cannot fold.
 *
 * The register constraints are width-correct: the 64-bit "S" register for
 * the flags argument. Using the 32-bit "d" constraint leaves the upper half
 * of rsi undefined and the kernel returns EINVAL. */
#include <unistd.h>
#include <sys/syscall.h>


#ifndef SYS_pipe2
#  if defined(__x86_64__)
#    define SYS_pipe2 293
#  elif defined(__i386__)
#    define SYS_pipe2 358
#  elif defined(__aarch64__)
#    define SYS_pipe2 59
#  elif defined(__arm__)
#    define SYS_pipe2 359
#  elif defined(__riscv)
#    define SYS_pipe2 59
#  elif defined(__powerpc64__)
#    define SYS_pipe2 331
#  elif defined(__s390x__)
#    define SYS_pipe2 328
#  endif
#endif

#ifdef SYS_pipe2
__attribute__((noinline, noclone, optimize("no-optimize-sibling-calls")))
int cs_pipe(int fds[2])
{
    long r;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"((long)SYS_pipe2), "D"(fds), "S"(0L)
                     : "rcx", "r11", "memory");
    return (int)r;
}
#else
__attribute__((noinline, noclone))
int cs_pipe(int fds[2])
{
    /* Opaque through the volatile pointer: GCC cannot prove this is a
     * no-op, so it must keep the call and store the fds. */
    int (*volatile fn)(int *) = pipe;
    return fn(fds);
}
#endif
