#pragma once

#include "base/base.h"
#include "render/draw.h"

struct App;

// The title strip is the top row of the window: the system's window buttons, one button per
// project, a "+" button that adds a project, and room to move the window by.

// Draws the strip into `rectangle` and applies the presses on its buttons. O(projects).
void title_strip_draw(App *app, Rectangle rectangle);
