// Stand-in for the Background Log Flush plugin: only its file name and one function matter.
#include <windows.h>
extern "C" __declspec(dllexport) BOOL WINAPI StandInFlush(HANDLE file) {
	return FlushFileBuffers(file);
}
