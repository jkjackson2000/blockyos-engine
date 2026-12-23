// SPDX-License-Identifier: MIT
// Copyright (c) 2026 BlockyOS contributors
#pragma once

#include <cstdio>
#include <string>

// The look shared by the client's own forms. Follows size[]. The art comes
// from the game, and matches the inventory drawn by inventory.lua.
inline constexpr const char *PANEL_STYLE =
		"bgcolor[#00000000;both;#10251C88]"
		"background9[0,0;0,0;blockyos_panel.png;true;8]"
		"style_type[label;textcolor=#3A2318]"
		"style_type[button,image_button;border=false;bgimg=blockyos_button.png;bgimg_middle=3;textcolor=#FFF8E4]"
		"style_type[button:hovered,image_button:hovered;bgimg=blockyos_button.png^\\[colorize:#FFF5DD:36]"
		"style_type[box;colors=#50483F;bordercolors=#271715,#FFF5DD,#FFF5DD,#271715;borderwidths=-2]"
		"tableoptions[background=#50483F;color=#FFF8E4;border=false;rowheight=1.4;"
		"highlight=#557F38;highlight_text=#FFF8E4]"
		"listcolors[#00000000;#FFFFFF38;#00000000;#271715;#FFF8E4]";

// The button that goes ahead.
inline std::string goButton(const std::string &name)
{
	return "style[" + name + ";bgimg=blockyos_button_go.png]"
			"style[" + name + ":hovered;bgimg=blockyos_button_go.png^\\[colorize:#FFF5DD:36]";
}

// An icon without a wooden button behind it.
inline std::string bareButton(const std::string &name)
{
	return "style[" + name + "," + name + ":hovered;bgimg=]";
}

// A table field reads "CHG:row:column", or "DCL" for a double-click or Enter.
struct TableEvent {
	size_t row = 0; // from 1, zero if nothing is selected
	bool activated = false;

	explicit TableEvent(const std::string &field)
	{
		activated = field.rfind("DCL:", 0) == 0;
		if (activated || field.rfind("CHG:", 0) == 0)
			sscanf(field.c_str() + 4, "%zu", &row);
	}
};
