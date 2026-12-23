#pragma once

// Test-only: prints a backtrace when a test crashes (not on Windows, where the
// test runner reports the exception itself). Output is not buffered, so it shows
// how far a test that crashed or hangs has come.

#include <cstdio>

#ifndef _WIN32

#include <execinfo.h>
#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <iostream>

inline void signalHandler(int sig) {
	const int max_frames = 128;
	void* buffer[max_frames];

	std::cerr << "\n=== SIGNAL " << sig << " CAUGHT ===" << std::endl;

	int nptrs = backtrace(buffer, max_frames);
	std::cerr << "Backtrace (" << nptrs << " frames):" << std::endl;

	char** symbols = backtrace_symbols(buffer, nptrs);
	if (symbols) {
		for (int i = 0; i < nptrs; i++) {
			std::cerr << symbols[i] << std::endl;
		}
		free(symbols);
	}

	std::cerr << "=== END BACKTRACE ===" << std::endl;
	_exit(1);
}

inline void installCrashHandler() {
	setvbuf(stdout, nullptr, _IONBF, 0);
	signal(SIGSEGV, signalHandler);
	signal(SIGABRT, signalHandler);
}

#else

inline void installCrashHandler() {
	setvbuf(stdout, nullptr, _IONBF, 0);
}

#endif
