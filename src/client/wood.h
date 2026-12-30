// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors
#pragma once

#include "util/string.h"
#include <IVideoDriver.h>
#include <string>

// Player-visible names come from apps and bots. Show them on one short line.
inline std::string caption(const std::string &name, size_t limit = 24)
{
	auto text = utf8_to_wide(name);
	for (auto &c : text)
		if (c < 32 || c == 127)
			c = ' ';
	if (text.size() > limit)
		text = text.substr(0, limit - 3) + L"...";
	return wide_to_utf8(text);
}

// Recessed edges and a lit upper lip match the in-world wooden inventory.
// `unit` is the size of one edge pixel, for dense displays.
inline void panel(video::IVideoDriver *driver, core::rect<s32> r, video::SColor face, int unit = 1)
{
	const int l = r.UpperLeftCorner.X, t = r.UpperLeftCorner.Y;
	const int b = r.LowerRightCorner.Y, right = r.LowerRightCorner.X;
	const int rim = 2 * unit, lip = 5 * unit;
	const u32 a = face.getAlpha();
	driver->draw2DRectangle({a, 34, 19, 17}, r);
	driver->draw2DRectangle({a, 232, 169, 84}, {l+rim,t+rim,right-rim,b-rim});
	driver->draw2DRectangle({a, 100, 52, 30}, {l+lip,t+lip,right-rim,b-rim});
	driver->draw2DRectangle(face, {l+lip,t+lip,right-lip,b-lip});
}
