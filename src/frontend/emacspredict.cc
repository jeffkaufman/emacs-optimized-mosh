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

#include "src/frontend/emacspredict.h"

using namespace Terminal;

namespace EmacsPredict {

static bool is_bar_cell( const Cell& c )
{
  const Renditions& r = c.get_renditions();
  return r.get_attribute( Renditions::inverse ) || r.get_background_rendition() != 0;
}

bool is_bar_row( const Framebuffer& fb, int row )
{
  if ( row < 0 || row >= fb.ds.get_height() ) {
    return false;
  }
  for ( int col = 0; col < fb.ds.get_width(); col++ ) {
    if ( !is_bar_cell( *fb.get_cell( row, col ) ) ) {
      return false;
    }
  }
  return true;
}

bool find_window( const Framebuffer& fb, int row, int& top, int& bottom )
{
  const int height = fb.ds.get_height();
  if ( row < 0 || row >= height || is_bar_row( fb, row ) ) {
    return false;
  }

  /* The window ends just above the next mode line.  There has to be a
     minibuffer row below the lowest mode line, so a bar on the last row
     doesn't count. */
  int mode_line = -1;
  for ( int r = row + 1; r < height - 1; r++ ) {
    if ( is_bar_row( fb, r ) ) {
      mode_line = r;
      break;
    }
  }
  if ( mode_line < 0 ) {
    return false;
  }

  int t = row;
  while ( t > 0 && !is_bar_row( fb, t - 1 ) ) {
    t--;
  }

  top = t;
  bottom = mode_line - 1;
  return true;
}

/* Column after the last non-blank cell, or -1 if the row has wide or
   unusual cells we don't want to reason about. */
static int text_end( const Framebuffer& fb, int row )
{
  int end = 0;
  for ( int col = 0; col < fb.ds.get_width(); col++ ) {
    const Cell& c = *fb.get_cell( row, col );
    if ( c.get_wide() || c.get_fallback() ) {
      return -1;
    }
    if ( !c.is_blank() ) {
      end = col + 1;
    }
  }
  return end;
}

bool predict_vertical( const Framebuffer& fb, int row, int col, int goal, int dir, int& new_row, int& new_col )
{
  const int width = fb.ds.get_width();
  int top, bottom;
  if ( !find_window( fb, row, top, bottom ) ) {
    return false;
  }
  if ( col < 0 || col >= width || goal < 0 || goal >= width - 1 ) {
    return false;
  }

  const int target = row + dir;
  if ( target < top || target > bottom ) {
    /* Emacs would scroll (by default, recentering), showing text we don't
       have. */
    return false;
  }

  const int end = text_end( fb, target );
  if ( end < 0 ) {
    return false;
  }

  if ( dir > 0 && end == 0 ) {
    /* Past the end of the buffer Emacs shows blank rows, which look just
       like empty lines.  If nothing below is non-blank, we might be at the
       end of the buffer, where next-line doesn't move. */
    bool text_below = false;
    for ( int r = target + 1; r <= bottom && !text_below; r++ ) {
      text_below = text_end( fb, r ) != 0;
    }
    if ( !text_below ) {
      return false;
    }
  }
  if ( end >= width ) {
    /* A continuation or truncation glyph fills the last column, so the
       line is at least as long as goal. */
    new_col = goal;
  } else {
    new_col = goal < end ? goal : end;
  }
  if ( new_col >= width - 1 ) {
    return false;
  }
  new_row = target;
  return true;
}

int minibuffer_row_for_mx( const Framebuffer& fb, int cursor_row )
{
  const int height = fb.ds.get_height();
  int top, bottom;
  if ( !find_window( fb, cursor_row, top, bottom ) ) {
    return -1;
  }
  /* The bottom window's mode line should be just above the minibuffer. */
  if ( !is_bar_row( fb, height - 2 ) || is_bar_row( fb, height - 1 ) ) {
    return -1;
  }
  return height - 1;
}

}
