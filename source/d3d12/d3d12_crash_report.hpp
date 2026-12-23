/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause OR MIT
 */

#pragma once

#ifdef TRACY_ENABLE

#include <tracy/Tracy.hpp>
#include <algorithm> // std::min
#include <cstdarg>
#include <cstdio>
#include <string>

// Collects the lines of a crash report into red profiler messages, which are limited to 64 KiB each
class D3D12CrashReport
{
public:
	explicit D3D12CrashReport(const char *title) : _text(title) {}
	~D3D12CrashReport() { flush(); }

	void line(const char *format, ...)
	{
		char buffer[512];
		va_list args;
		va_start(args, format);
		const int length = std::vsnprintf(buffer, sizeof(buffer), format, args);
		va_end(args);
		if (length <= 0)
			return;

		if (_text.size() + sizeof(buffer) > 8000)
			flush();
		if (!_text.empty())
			_text += '\n';
		_text.append(buffer, std::min<size_t>(length, sizeof(buffer) - 1));
	}

private:
	void flush()
	{
		if (!_text.empty())
			TracyMessageC(_text.data(), _text.size(), 0xFF3333);
		_text.clear();
	}

	std::string _text;
};

#endif
