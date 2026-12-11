/*
HOST_DEBUG.C

Fault reports for the PS4 port: a fault that is not the write tracking's
(host_memory.c) is written to the log with the registers and the guest's
frame chain, before the crash handler of the PS4 runtime (crash.log) takes
over. Guest addresses are the image's own: symbolize them with
llvm-symbolizer --obj=build/ps4/halo_guest.elf.
*/

#include "host.h"

#include <signal.h>
#include <string.h>
#include <ucontext.h>

static __thread const char *thread_name;

void host_debug_thread_started(const char *name)
{
	thread_name = name;
}

void host_debug_thread_exited(void)
{
	thread_name = NULL;
}

static int in_image(uint64_t address)
{
	return address >= host_image.base && address < host_image.end;
}

void host_debug_report_fault(int signal_number, siginfo_t *information, void *context)
{
	const ucontext_t *ucontext = context;
	const mcontext_t *registers = &ucontext->uc_mcontext;
	uint64_t rip = (uint64_t)registers->mc_rip, rbp = (uint64_t)registers->mc_rbp;
	int index;

	host_logf(HOST_LOG_ERROR, "signal %d at address %p on thread %s: rip %016llx rsp %016llx rbp %016llx%s",
		signal_number, information->si_addr, thread_name ? thread_name : "?", (unsigned long long)rip,
		(unsigned long long)registers->mc_rsp, (unsigned long long)rbp,
		in_image(rip) ? " (in the game: llvm-symbolizer --obj=halo_guest.elf)" : "");
	host_logf(HOST_LOG_ERROR, "  rax %016llx rbx %016llx rcx %016llx rdx %016llx",
		(unsigned long long)registers->mc_rax, (unsigned long long)registers->mc_rbx,
		(unsigned long long)registers->mc_rcx, (unsigned long long)registers->mc_rdx);
	host_logf(HOST_LOG_ERROR, "  rsi %016llx rdi %016llx r8  %016llx r9  %016llx",
		(unsigned long long)registers->mc_rsi, (unsigned long long)registers->mc_rdi,
		(unsigned long long)registers->mc_r8, (unsigned long long)registers->mc_r9);
	host_logf(HOST_LOG_ERROR, "  r10 %016llx r11 %016llx r12 %016llx r13 %016llx",
		(unsigned long long)registers->mc_r10, (unsigned long long)registers->mc_r11,
		(unsigned long long)registers->mc_r12, (unsigned long long)registers->mc_r13);
	host_logf(HOST_LOG_ERROR, "  r14 %016llx r15 %016llx err %llx",
		(unsigned long long)registers->mc_r14, (unsigned long long)registers->mc_r15,
		(unsigned long long)registers->mc_err);
	/* the guest's frame records: the caller's rbp and the return address,
	8 bytes each (x32 pushes them as 64-bit values) */
	for (index = 0; index < 24 && rbp && rbp < 0x100000000ULL && (rbp & 7) == 0; index++)
	{
		const uint64_t *frame = (const uint64_t *)(uintptr_t)rbp;

		if (!host_low_owns(rbp, 16))
			break;
		host_logf(HOST_LOG_ERROR, "  frame %2d: return %016llx%s", index, (unsigned long long)frame[1],
			in_image(frame[1]) ? " (game)" : "");
		rbp = frame[0];
	}
}
