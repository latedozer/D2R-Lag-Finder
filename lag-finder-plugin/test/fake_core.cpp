// Stand-in for D2RCore.dll: it imports FlushFileBuffers, as D2RLoader's log writer does.
#include <windows.h>
extern "C" __declspec(dllexport) BOOL CoreFlush(HANDLE file) {
	return FlushFileBuffers(file);
}
