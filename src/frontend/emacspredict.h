/*
    Mosh: the mobile shell
    Copyright 2012 Keith Winstein

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef EMACS_PREDICT_HPP
#define EMACS_PREDICT_HPP

#include "src/terminal/terminalframebuffer.h"

/* Screen-only heuristics for predicting what a terminal Emacs will do with
   a few keys.  These only look at the framebuffer; the PredictionEngine is
   responsible for deciding whether to trust and display the results. */
namespace EmacsPredict {

/* A full-width row drawn entirely in a highlighted face, as Emacs draws a
   mode line (inverse video on 8/16 color terminals, a grey background on
   256 color ones). */
bool is_bar_row( const Terminal::Framebuffer& fb, int row );

/* If row is a text row of an Emacs window, set top and bottom to the first
   and last text rows of that window and return true.  The window must have
   a mode line below it, and must not be the minibuffer. */
bool find_window( const Terminal::Framebuffer& fb, int row, int& top, int& bottom );

/* Predict where the cursor lands after previous-line (dir = -1) or
   next-line (dir = +1) from (row, col), with goal column goal.  Returns
   false if the move can't be predicted from what's on screen, for example
   because Emacs would have to scroll. */
bool predict_vertical( const Terminal::Framebuffer& fb, int row, int col, int goal, int dir, int& new_row, int& new_col );

/* The row M-x's prompt appears on (the minibuffer), or -1 if the screen
   doesn't look like Emacs with the cursor in a normal window. */
int minibuffer_row_for_mx( const Terminal::Framebuffer& fb, int cursor_row );

}

#endif
