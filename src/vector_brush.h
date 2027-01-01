// Copyright (c) 2026, Aegisub contributors
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#pragma once

#include "spline.h"

/// 在样条坐标系中对圆形画笔轨迹执行布尔并集（绘制）或差集（擦除）。
bool PaintVectorStroke(Spline& spline, std::vector<Vector2D> const& points, float radius, bool erase);
