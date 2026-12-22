#pragma once

#include "base/base.h"
#include "render/draw.h"

struct App;

// The tab strip shows one button per tab of the active project: the file name, a mark while the
// document is unsaved, a close button. A press makes the tab the active one, a press on its close
// button or a middle press closes it. Tabs that do not fit are a row that scrolls
// (app/strip_button.h): with its scroll buttons, with scroll events over the strip, and by itself
// whenever another tab becomes the active one.

// Draws the strip into `rectangle` and applies what the pointer did to it. O(tabs of the project),
// each with the bytes of its file name.
void tab_strip_draw(App *app, Rectangle rectangle);
