// Checks the repair trace's logging stub (same macro as repair_check.h): a call through it must
// reach the original with every argument (integer, stack and float) and its return value
// intact, and the logger must see the arguments where repair_check.h reads them.
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
uint64_t LfOrig[16] asm("lf_orig") __attribute__((used)) = {};
uint64_t g_seen[11] = {};
int      g_index    = -1;

extern "C" void LfLog(int index, const uint64_t* frame) asm("lf_log") __attribute__((used));
void LfLog(int index, const uint64_t* frame) {
	g_index = index;
	memcpy(g_seen, frame, sizeof(g_seen));
	// clobber what a C function may clobber, as the real logger could
	volatile double scratch = 1.0;
	for (int i = 0; i < 8; ++i) {
		scratch = scratch * 3.25 + i;
	}
}

#define LF_STUB(N)                                                                                         \
	".globl lf_stub" #N "\n"                                                                               \
	"lf_stub" #N ":\n"                                                                                     \
	"  push rcx\n  push rdx\n  push r8\n  push r9\n"                                                       \
	"  sub rsp, 0x68\n"                                                                                    \
	"  movdqu [rsp+0x20], xmm0\n  movdqu [rsp+0x30], xmm1\n  movdqu [rsp+0x40], xmm2\n  movdqu [rsp+0x50], xmm3\n" \
	"  mov ecx, " #N "\n"                                                                                  \
	"  lea rdx, [rsp+0x68]\n"                                                                              \
	"  call lf_log\n"                                                                                      \
	"  movdqu xmm0, [rsp+0x20]\n  movdqu xmm1, [rsp+0x30]\n  movdqu xmm2, [rsp+0x40]\n  movdqu xmm3, [rsp+0x50]\n" \
	"  add rsp, 0x68\n"                                                                                    \
	"  pop r9\n  pop r8\n  pop rdx\n  pop rcx\n"                                                           \
	"  jmp qword ptr [rip + lf_orig + " #N "*8]\n"

asm(".intel_syntax noprefix\n.text\n" LF_STUB(0) LF_STUB(3) ".att_syntax prefix\n");
extern "C" void LfStub0() asm("lf_stub0");
extern "C" void LfStub3() asm("lf_stub3");

uint64_t g_got[6] = {};
double   g_gotFloat = 0;
uint64_t Original(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
	g_got[0] = a; g_got[1] = b; g_got[2] = c; g_got[3] = d; g_got[4] = e; g_got[5] = f;
	return a + b + c + d + e + f;
}
double OriginalFloat(double a, double b, double c, double d) {
	g_gotFloat = a + b * 10 + c * 100 + d * 1000;
	return g_gotFloat;
}
int g_bad = 0;
void Check(bool ok, const char* what) {
	printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
	g_bad += ok ? 0 : 1;
}
}

int main() {
	LfOrig[0] = reinterpret_cast<uint64_t>(&Original);
	using Six = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
	const uint64_t r = reinterpret_cast<Six>(&LfStub0)(0x1111, 72, 0x3333, 0x4444, 0x5555, 0x6666);
	Check(r == 0x1111 + 72 + 0x3333 + 0x4444 + 0x5555 + 0x6666, "return value passes through");
	Check(g_got[0] == 0x1111 && g_got[1] == 72 && g_got[2] == 0x3333 && g_got[3] == 0x4444 && g_got[4] == 0x5555 && g_got[5] == 0x6666,
	      "the original gets all six arguments");
	Check(g_index == 0, "the logger is told which watch it is");
	Check(g_seen[3] == 0x1111 && g_seen[2] == 72 && g_seen[1] == 0x3333 && g_seen[0] == 0x4444, "logger frame: rcx rdx r8 r9 at [3] [2] [1] [0]");
	Check(g_seen[9] == 0x5555 && g_seen[10] == 0x6666, "logger frame: 5th and 6th arguments at [9] and [10]");
	LfOrig[3] = reinterpret_cast<uint64_t>(&OriginalFloat);
	using Four = double (*)(double, double, double, double);
	const double f = reinterpret_cast<Four>(&LfStub3)(1.0, 2.0, 3.0, 4.0);
	Check(f == 4321.0 && g_index == 3, "float arguments survive the logger");
	printf(g_bad == 0 ? "stub test passed\n" : "stub test FAILED\n");
	return g_bad == 0 ? 0 : 1;
}
