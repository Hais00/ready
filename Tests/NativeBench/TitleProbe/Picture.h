// SPDX-License-Identifier: GPL-3.0-only
// The picture of the window title, for the program that draws it and for the host that receives it.
// Two rows of blocks carry the number of the frame and its complement as black and white: a picture
// that was compressed on the way can still be read, and a torn or stale one cannot pass.
#pragma once
enum { PictureWidth = 1280, PictureHeight = 720, PictureBits = 16, PictureBlock = PictureWidth / PictureBits };
