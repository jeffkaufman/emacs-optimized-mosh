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

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <vector>

using namespace Terminal;

namespace EmacsPredict {

/* How long after the server acknowledges a key we'll believe Emacs just
   hasn't redrawn yet, rather than that our prediction was wrong. */
static const uint64_t REDRAW_GRACE = 300;

/* Emacs's default fill-column: in auto-fill-mode a space beyond this
   rewraps the line. */
static const int FILL_COLUMN = 70;

static const size_t MAX_KEYS = 500;

/* Set MOSH_EMACS_DEBUG to a file name to log what the engine decides.
   Doesn't log typed text. */
static void debug( const char* fmt, ... )
{
  static FILE* f = getenv( "MOSH_EMACS_DEBUG" ) ? fopen( getenv( "MOSH_EMACS_DEBUG" ), "a" ) : nullptr;
  if ( !f ) {
    return;
  }
  va_list ap;
  va_start( ap, fmt );
  vfprintf( f, fmt, ap );
  va_end( ap );
  fputc( '\n', f );
  fflush( f );
}

/* ---- Reading the screen ---- */

bool is_bar_row( const Framebuffer& fb, int row )
{
  if ( row < 0 || row >= fb.ds.get_height() ) {
    return false;
  }
  for ( int col = 0; col < fb.ds.get_width(); col++ ) {
    const Renditions& r = fb.get_cell( row, col )->get_renditions();
    if ( !r.get_attribute( Renditions::inverse ) && r.get_background_rendition() == 0 ) {
      return false;
    }
  }
  return true;
}

static int last_bar_row( const Framebuffer& fb )
{
  for ( int r = fb.ds.get_height() - 2; r > 0; r-- ) {
    if ( is_bar_row( fb, r ) ) {
      return r;
    }
  }
  return -1;
}

bool looks_like_emacs( const Framebuffer& fb )
{
  return last_bar_row( fb ) > 0 && !is_bar_row( fb, fb.ds.get_height() - 1 );
}

bool find_window( const Framebuffer& fb, int row, int& top, int& bottom )
{
  const int height = fb.ds.get_height();
  if ( row < 0 || row >= height || is_bar_row( fb, row ) ) {
    return false;
  }
  int r = row + 1;
  while ( r < height - 1 && !is_bar_row( fb, r ) ) {
    r++;
  }
  if ( r >= height - 1 ) {
    return false;
  }
  bottom = r - 1;
  top = row;
  while ( top > 0 && !is_bar_row( fb, top - 1 ) ) {
    top--;
  }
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

static std::string row_text( const Framebuffer& fb, int row )
{
  std::string s;
  for ( int col = 0; col < fb.ds.get_width(); col++ ) {
    const Cell& c = *fb.get_cell( row, col );
    if ( c.is_blank() ) {
      s.push_back( ' ' );
    } else {
      c.print_grapheme( s );
    }
  }
  return s;
}

/* Emacs only uses the last column for a continuation or truncation glyph. */
static bool full_row( const Framebuffer& fb, int row )
{
  return !fb.get_cell( row, fb.ds.get_width() - 1 )->is_blank();
}

static bool continued( const Framebuffer& fb, int row )
{
  std::string s;
  fb.get_cell( row, fb.ds.get_width() - 1 )->print_grapheme( s );
  return s == "\\";
}

/* Blank rows past the end of the buffer look just like empty lines, so if
   everything from row down is blank we might be at the end of the buffer. */
static bool maybe_past_end( const Framebuffer& fb, int row, int bottom )
{
  for ( int r = row; r <= bottom; r++ ) {
    if ( text_end( fb, r ) != 0 ) {
      return false;
    }
  }
  return true;
}

/* ---- Changing it ---- */

static void move_to( Framebuffer& fb, int row, int col )
{
  fb.ds.move_row( row, false );
  fb.ds.move_col( col, false, false );
}

static void set_cell( Framebuffer& fb, int row, int col, wchar_t ch, const Renditions& renditions )
{
  Cell* c = fb.get_mutable_cell( row, col );
  c->reset( 0 );
  c->set_renditions( renditions );
  if ( ch != L' ' ) {
    c->append( ch );
  }
}

static void clear_from( Framebuffer& fb, int row, int col )
{
  for ( ; col < fb.ds.get_width(); col++ ) {
    set_cell( fb, row, col, L' ', Renditions( 0 ) );
  }
}

/* Typed text usually looks like what it follows.  On slow links we also
   underline it until the server confirms it. */
static Renditions typed_renditions( const Cell* previous, wchar_t ch, bool underline )
{
  Renditions r = previous ? previous->get_renditions() : Renditions( 0 );
  if ( underline ) {
    r.set_attribute( Renditions::underlined, ch != L' ' );
  }
  return r;
}

static bool insert_char( Framebuffer& fb, int row, int col, wchar_t ch, bool underline )
{
  const int width = fb.ds.get_width();
  const int end = text_end( fb, row );
  if ( end < 0 || std::max( end, col ) + 1 >= width || wcwidth( ch ) != 1 ) {
    return false;
  }
  for ( int c = std::max( end, col ); c > col; c-- ) {
    *fb.get_mutable_cell( row, c ) = Cell( *fb.get_cell( row, c - 1 ) );
  }
  set_cell( fb, row, col, ch, typed_renditions( col > 0 ? fb.get_cell( row, col - 1 ) : nullptr, ch, underline ) );
  move_to( fb, row, col + 1 );
  return true;
}

static void delete_char( Framebuffer& fb, int row, int col )
{
  const int width = fb.ds.get_width();
  for ( int c = col; c + 1 < width; c++ ) {
    *fb.get_mutable_cell( row, c ) = Cell( *fb.get_cell( row, c + 1 ) );
  }
  clear_from( fb, row, width - 1 );
}

/* A buffer line, which may be wrapped over several screen rows. */
struct Line
{
  int first, last;         /* rows */
  int point;               /* index into cells, if the cursor's on this line */
  std::vector<Cell> cells; /* without trailing spaces, which we can't see */
};

static bool read_line( const Framebuffer& fb, int row, int top, int bottom, Line& line )
{
  const int per_row = fb.ds.get_width() - 1;
  line.first = line.last = row;
  while ( line.first > top && continued( fb, line.first - 1 ) ) {
    line.first--;
  }
  while ( line.last < bottom && continued( fb, line.last ) ) {
    line.last++;
  }
  if ( full_row( fb, line.last ) ) {
    return false; /* truncated, or runs off the window */
  }
  line.cells.clear();
  for ( int r = line.first; r <= line.last; r++ ) {
    const int end = text_end( fb, r );
    if ( end < 0 ) {
      return false;
    }
    for ( int c = 0; c < ( r < line.last ? per_row : end ); c++ ) {
      line.cells.push_back( *fb.get_cell( r, c ) );
    }
  }
  line.point = ( fb.ds.get_cursor_row() - line.first ) * per_row + fb.ds.get_cursor_col();
  if ( row == fb.ds.get_cursor_row() ) {
    while ( int( line.cells.size() ) < line.point ) {
      line.cells.push_back( Cell( 0 ) );
    }
  }
  return true;
}

/* Replace rows first to last with these lines, moving the rows below up or
   down to fit, and put the cursor at index point of line point_line. */
static bool write_lines( Framebuffer& fb,
                         int first,
                         int last,
                         int bottom,
                         const std::vector<std::vector<Cell>>& lines,
                         size_t point_line,
                         int point )
{
  const int per_row = fb.ds.get_width() - 1;
  std::vector<Row> below;
  for ( int r = last + 1; r <= bottom; r++ ) {
    below.push_back( *fb.get_row( r ) );
  }

  int r = first, cursor_row = -1;
  for ( size_t i = 0; i < lines.size(); i++ ) {
    const int size = lines[i].size();
    if ( size > 0 && size % per_row == 0 ) {
      return false; /* not sure where Emacs wraps this */
    }
    const int rows = size / per_row + 1;
    if ( i == point_line ) {
      cursor_row = r + point / per_row;
    }
    for ( int k = 0; k < rows && r <= bottom; k++, r++ ) {
      clear_from( fb, r, 0 );
      for ( int c = 0; c < per_row && k * per_row + c < size; c++ ) {
        *fb.get_mutable_cell( r, c ) = lines[i][k * per_row + c];
      }
      if ( k + 1 < rows ) {
        set_cell( fb, r, per_row, L'\\', Renditions( 0 ) );
      }
    }
  }
  if ( cursor_row < 0 || cursor_row > bottom ) {
    return false; /* scrolls */
  }
  for ( size_t i = 0; r <= bottom; i++, r++ ) {
    if ( i < below.size() ) {
      *fb.get_mutable_row( r ) = below[i];
    } else {
      clear_from( fb, r, 0 ); /* text we haven't seen: blank for now */
    }
  }
  move_to( fb, cursor_row, point % per_row );
  return true;
}

static bool cell_is( const Cell& c, char ch )
{
  if ( ch == ' ' ) {
    return c.is_blank();
  }
  std::string s;
  c.print_grapheme( s );
  return s.size() == 1 && s[0] == ch;
}

static bool auto_fill_on( const Framebuffer& fb, int bottom )
{
  return row_text( fb, bottom + 1 ).find( "Fill" ) != std::string::npos;
}

/* ---- Words ---- */

struct Pos
{
  int row, col;
};

static int ascii( const Cell& c )
{
  if ( c.is_blank() ) {
    return ' ';
  }
  std::string s;
  c.print_grapheme( s );
  return s.size() == 1 ? s[0] : -1;
}

/* What counts as part of a word, which depends on the major mode. */
class WordSyntax
{
private:
  bool text, markup, go;

public:
  WordSyntax( const Framebuffer& fb, int bottom ) : text( false ), markup( false ), go( false )
  {
    std::string bar = row_text( fb, bottom + 1 );
    go = bar.find( "(Go" ) != std::string::npos;
    for ( char& c : bar ) {
      c = tolower( c );
    }
    text = bar.find( "(text" ) != std::string::npos;
    markup = bar.find( "html" ) != std::string::npos || bar.find( "(fundamental" ) != std::string::npos;
  }

  /* 1 if it's in a word, 0 if not, -1 if we don't know */
  int in_word( const Cell& cell ) const
  {
    const int c = ascii( cell );
    if ( c < 0 ) {
      return -1;
    }
    return isalnum( c ) || ( c == '\'' && text ) || ( ( c == '$' || c == '%' ) && ( text || markup ) )
           || ( c == '_' && go );
  }
};

/* Number of columns of buffer text on this row, or -1 if we can't tell. */
static int row_length( const Framebuffer& fb, int row )
{
  if ( full_row( fb, row ) ) {
    return continued( fb, row ) && text_end( fb, row ) >= 0 ? fb.ds.get_width() - 1 : -1;
  }
  return text_end( fb, row );
}

static bool word_right( const Framebuffer& fb, int bottom, const WordSyntax& syntax, Pos& p )
{
  bool in_word = false;
  while ( true ) {
    const int length = row_length( fb, p.row );
    if ( length < 0 ) {
      return false;
    }
    for ( ; p.col < length; p.col++ ) {
      const int w = syntax.in_word( *fb.get_cell( p.row, p.col ) );
      if ( w < 0 ) {
        return false;
      }
      if ( in_word && !w ) {
        return true;
      }
      in_word = w;
    }
    if ( in_word && !full_row( fb, p.row ) ) {
      return true;
    }
    if ( p.row == bottom ) {
      return false;
    }
    p.row++;
    p.col = 0;
  }
}

static bool word_left( const Framebuffer& fb, int top, const WordSyntax& syntax, Pos& p )
{
  bool in_word = false;
  while ( true ) {
    for ( ; p.col > 0; p.col-- ) {
      const int w = syntax.in_word( *fb.get_cell( p.row, p.col - 1 ) );
      if ( w < 0 ) {
        return false;
      }
      if ( in_word && !w ) {
        return true;
      }
      in_word = w;
    }
    if ( in_word && ( p.row == top || !full_row( fb, p.row - 1 ) ) ) {
      return true;
    }
    if ( p.row == top ) {
      return false;
    }
    p.row--;
    p.col = row_length( fb, p.row );
    if ( p.col < 0 ) {
      return false;
    }
  }
}

static int index_in( const Framebuffer& fb, const Line& line, const Pos& p )
{
  return ( p.row - line.first ) * ( fb.ds.get_width() - 1 ) + p.col;
}

/* ---- Killing ---- */

static void add_kill( Context& context, bool append, bool before, const Text& text )
{
  if ( !append ) {
    context.kill = std::make_shared<const Text>( text );
  } else if ( context.kill ) {
    Text joined = before ? text : *context.kill;
    const Text& rest = before ? *context.kill : text;
    joined.back().insert( joined.back().end(), rest.front().begin(), rest.front().end() );
    joined.insert( joined.end(), rest.begin() + 1, rest.end() );
    context.kill = std::make_shared<const Text>( joined );
  }
  /* else it's added to something we don't know, so we still don't know */
  context.last_kill = true;
}

static bool is_kill( Op op )
{
  return op == Op::KillLine || op == Op::KillWord || op == Op::BackwardKillWord;
}

/* Update context for a key we couldn't predict, other than the goal. */
static void skip_key( Context& context, const Key& key )
{
  const bool may_kill = is_kill( key.op ) || key.op == Op::Unknown || key.op == Op::MetaX;
  if ( may_kill ) {
    context.kill.reset();
  }
  context.last_kill = may_kill;
  context.last_one_space = key.op == Op::OneSpace;
}

/* Delete from a to b, which may be on different lines. */
static bool delete_range( Framebuffer& fb, int top, int bottom, const Pos& a, const Pos& b, Text& deleted )
{
  Line first, last;
  if ( !read_line( fb, a.row, top, bottom, first ) || !read_line( fb, b.row, top, bottom, last ) ) {
    return false;
  }
  const int from = index_in( fb, first, a ), to = index_in( fb, last, b );
  if ( from > int( first.cells.size() ) || to > int( last.cells.size() ) ) {
    return false;
  }
  deleted.clear();
  if ( first.first == last.first ) {
    deleted.emplace_back( first.cells.begin() + from, first.cells.begin() + to );
  } else {
    deleted.emplace_back( first.cells.begin() + from, first.cells.end() );
    for ( int r = first.last + 1; r < last.first; ) {
      Line middle;
      if ( !read_line( fb, r, top, bottom, middle ) ) {
        return false;
      }
      deleted.push_back( middle.cells );
      r = middle.last + 1;
    }
    deleted.emplace_back( last.cells.begin(), last.cells.begin() + to );
  }
  std::vector<Cell> rest( first.cells.begin(), first.cells.begin() + from );
  rest.insert( rest.end(), last.cells.begin() + to, last.cells.end() );
  return write_lines( fb, first.first, last.last, bottom, { rest }, 0, from );
}

static bool edit_words( Framebuffer& fb, const Key& key, int top, int bottom, bool append_kill, Context& context )
{
  const WordSyntax syntax( fb, bottom );
  const Pos point = { fb.ds.get_cursor_row(), fb.ds.get_cursor_col() };
  Pos target = point;

  if ( key.op == Op::KillWord || key.op == Op::BackwardKillWord ) {
    const bool back = key.op == Op::BackwardKillWord;
    if ( !( back ? word_left( fb, top, syntax, target ) : word_right( fb, bottom, syntax, target ) ) ) {
      return false;
    }
    Text deleted;
    if ( !delete_range( fb, top, bottom, back ? target : point, back ? point : target, deleted ) ) {
      return false;
    }
    add_kill( context, append_kill, back, deleted );
    return true;
  }

  Line line;
  if ( !read_line( fb, point.row, top, bottom, line ) ) {
    return false;
  }
  std::vector<Cell>& cells = line.cells;
  const int size = cells.size();

  if ( key.op == Op::TransposeWords ) {
    Pos start1 = point;
    if ( !word_left( fb, top, syntax, start1 ) ) {
      return false;
    }
    Pos end1 = start1;
    if ( !word_right( fb, bottom, syntax, end1 ) ) {
      return false;
    }
    Pos end2 = end1;
    if ( !word_right( fb, bottom, syntax, end2 ) ) {
      return false;
    }
    Pos start2 = end2;
    if ( !word_left( fb, top, syntax, start2 ) ) {
      return false;
    }
    const int s1 = index_in( fb, line, start1 ), e1 = index_in( fb, line, end1 );
    const int s2 = index_in( fb, line, start2 ), e2 = index_in( fb, line, end2 );
    if ( s1 < 0 || s2 < e1 || e2 > size ) {
      return false; /* not all on this line */
    }
    std::vector<Cell> swapped( cells.begin(), cells.begin() + s1 );
    swapped.insert( swapped.end(), cells.begin() + s2, cells.begin() + e2 );
    swapped.insert( swapped.end(), cells.begin() + e1, cells.begin() + s2 );
    swapped.insert( swapped.end(), cells.begin() + s1, cells.begin() + e1 );
    swapped.insert( swapped.end(), cells.begin() + e2, cells.end() );
    return write_lines( fb, line.first, line.last, bottom, { swapped }, 0, e2 );
  }

  /* Changing case. */
  if ( !word_right( fb, bottom, syntax, target ) ) {
    return false;
  }
  const int end = index_in( fb, line, target );
  if ( target.row > line.last || end > size ) {
    return false;
  }
  bool in_word = false;
  for ( int i = line.point; i < end; i++ ) {
    const int c = ascii( cells[i] );
    const bool upper = key.op == Op::Upcase || ( key.op == Op::Capitalize && !in_word );
    const int changed = upper ? toupper( c ) : tolower( c );
    if ( changed != c ) {
      const Renditions r = cells[i].get_renditions();
      cells[i].reset( 0 );
      cells[i].set_renditions( r );
      cells[i].append( changed );
    }
    in_word = syntax.in_word( cells[i] );
  }
  return write_lines( fb, line.first, line.last, bottom, { cells }, 0, end );
}

static bool edit_line( Framebuffer& fb,
                       const Key& key,
                       int top,
                       int bottom,
                       bool append_kill,
                       Context& context,
                       bool underline )
{
  const int row = fb.ds.get_cursor_row();
  Line line;
  if ( !read_line( fb, row, top, bottom, line ) ) {
    return false;
  }
  std::vector<Cell>& cells = line.cells;
  const int size = cells.size(), point = line.point;

  switch ( key.op ) {
    case Op::Insert: {
      if ( wcwidth( key.ch ) != 1 ) {
        return false;
      }
      Cell c( 0 );
      c.set_renditions( typed_renditions( point > 0 ? &cells[point - 1] : nullptr, key.ch, underline ) );
      c.append( key.ch );
      cells.insert( cells.begin() + point, c );
      if ( key.ch != L' ' || point + 1 <= FILL_COLUMN || !auto_fill_on( fb, bottom ) ) {
        return write_lines( fb, line.first, line.last, bottom, { cells }, 0, point + 1 );
      }
      /* Auto-fill breaks the line at the last space that leaves it short
         enough.  Stick to typing at the end of an unindented line. */
      if ( point != size || cells[0].is_blank() ) {
        return false;
      }
      Text lines;
      while ( int( cells.size() ) > FILL_COLUMN ) {
        int at = FILL_COLUMN;
        while ( at > 0 && !cells[at].is_blank() ) {
          at--;
        }
        if ( at == int( cells.size() ) - 1 ) {
          break; /* Only the space just typed is too far right: Emacs waits. */
        }
        /* By default Emacs won't break after the end of a sentence unless it
           has two spaces. */
        if ( at == 0 || cells[at - 1].is_blank() || cell_is( cells[at - 1], '.' )
             || cell_is( cells[at - 1], '?' ) || cell_is( cells[at - 1], '!' ) ) {
          return false;
        }
        lines.emplace_back( cells.begin(), cells.begin() + at );
        cells.erase( cells.begin(), cells.begin() + at + 1 );
      }
      lines.push_back( cells );
      return write_lines( fb, line.first, line.last, bottom, lines, lines.size() - 1, cells.size() );
    }

    case Op::Backspace:
      if ( point == 0 ) {
        Line previous;
        if ( line.first == top || !read_line( fb, line.first - 1, top, bottom, previous ) ) {
          return false;
        }
        const int joint = previous.cells.size();
        previous.cells.insert( previous.cells.end(), cells.begin(), cells.end() );
        return write_lines( fb, previous.first, line.last, bottom, { previous.cells }, 0, joint );
      }
      cells.erase( cells.begin() + point - 1 );
      return write_lines( fb, line.first, line.last, bottom, { cells }, 0, point - 1 );

    case Op::Delete:
    case Op::KillLine:
      if ( point >= size ) {
        Line next;
        if ( line.last == bottom || maybe_past_end( fb, line.last + 1, bottom )
             || !read_line( fb, line.last + 1, top, bottom, next ) ) {
          return false;
        }
        cells.insert( cells.end(), next.cells.begin(), next.cells.end() );
        if ( key.op == Op::KillLine ) {
          add_kill( context, append_kill, false, Text( 2 ) );
        }
        return write_lines( fb, line.first, next.last, bottom, { cells }, 0, point );
      }
      if ( key.op == Op::Delete ) {
        cells.erase( cells.begin() + point );
      } else {
        add_kill( context, append_kill, false, { { cells.begin() + point, cells.end() } } );
        cells.erase( cells.begin() + point, cells.end() );
      }
      return write_lines( fb, line.first, line.last, bottom, { cells }, 0, point );

    case Op::Newline:
    case Op::PlainNewline:
    case Op::OpenLine: {
      /* Electric indentation depends on the mode; only predict lines that
         aren't indented.  C-j and C-o don't indent. */
      if ( key.op == Op::Newline
           && ( ( size > 0 && cells[0].is_blank() ) || ( point < size && cells[point].is_blank() ) ) ) {
        return false;
      }
      if ( point > FILL_COLUMN && auto_fill_on( fb, bottom ) ) {
        return false;
      }
      const std::vector<Cell> head( cells.begin(), cells.begin() + point );
      const std::vector<Cell> tail( cells.begin() + point, cells.end() );
      if ( key.op == Op::OpenLine ) {
        return write_lines( fb, line.first, line.last, bottom, { head, tail }, 0, point );
      }
      return write_lines( fb, line.first, line.last, bottom, { head, tail }, 1, 0 );
    }

    case Op::TransposeChars: {
      /* At the end of a line this swaps the two characters before point. */
      const int at = point >= size ? point - 1 : point;
      if ( at < 1 ) {
        return false; /* swaps with a newline */
      }
      std::swap( cells[at - 1], cells[at] );
      return write_lines( fb, line.first, line.last, bottom, { cells }, 0, at + 1 );
    }

    case Op::DeleteSpace:
    case Op::OneSpace: {
      int from = point, to = point;
      while ( from > 0 && cells[from - 1].is_blank() ) {
        from--;
      }
      while ( to < size && cells[to].is_blank() ) {
        to++;
      }
      cells.erase( cells.begin() + from, cells.begin() + to );
      if ( key.op == Op::OneSpace ) {
        cells.insert( cells.begin() + from, Cell( 0 ) );
        from++;
      }
      return write_lines( fb, line.first, line.last, bottom, { cells }, 0, from );
    }

    case Op::JoinLine: {
      Line previous;
      if ( line.first == top || !read_line( fb, line.first - 1, top, bottom, previous ) ) {
        return false;
      }
      std::vector<Cell>& joined = previous.cells;
      while ( !joined.empty() && joined.back().is_blank() ) {
        joined.pop_back();
      }
      auto rest = cells.begin();
      while ( rest != cells.end() && rest->is_blank() ) {
        ++rest;
      }
      const int joint = joined.size();
      if ( joint > 0 && rest != cells.end() && !strchr( "([{", std::max( 1, ascii( joined.back() ) ) )
           && !strchr( ")]}", std::max( 1, ascii( *rest ) ) ) ) {
        joined.push_back( Cell( 0 ) );
      }
      joined.insert( joined.end(), rest, cells.end() );
      return write_lines( fb, previous.first, line.last, bottom, { joined }, 0, joint );
    }

    case Op::Yank: {
      if ( !context.kill ) {
        return false;
      }
      Text lines = *context.kill;
      for ( auto& l : lines ) {
        for ( Cell& c : l ) {
          if ( !c.is_blank() ) {
            Renditions r = c.get_renditions();
            r.set_attribute( Renditions::underlined, underline );
            c.set_renditions( r );
          }
        }
      }
      const int end = lines.back().size() + ( lines.size() == 1 ? point : 0 );
      lines.front().insert( lines.front().begin(), cells.begin(), cells.begin() + point );
      lines.back().insert( lines.back().end(), cells.begin() + point, cells.end() );
      return write_lines( fb, line.first, line.last, bottom, lines, lines.size() - 1, end );
    }

    default:
      return false;
  }
}

enum class Prompt
{
  None,
  ISearch,  /* typing goes to the search; most other keys end it */
  SingleKey /* each key is an answer, not text */
};

/* Is there something in the echo area that changes what keys do? */
static Prompt active_prompt( const Framebuffer& fb )
{
  const std::string echo = row_text( fb, fb.ds.get_height() - 1 );
  auto has = [&]( const char* text ) { return echo.find( text ) != std::string::npos; };
  if ( has( "I-search" ) ) {
    return Prompt::ISearch;
  }
  if ( has( "SPC to leave" ) /* ispell */ || has( "Query replacing" ) || has( "y or n" ) || has( "(y, n" ) ) {
    return Prompt::SingleKey;
  }
  return Prompt::None;
}

static bool apply_in_minibuffer( Framebuffer& fb, const Key& key, bool underline )
{
  const int row = fb.ds.get_cursor_row(), col = fb.ds.get_cursor_col();
  switch ( key.op ) {
    case Op::Insert:
      return insert_char( fb, row, col, key.ch, underline );
    case Op::Backspace:
      /* Don't delete into the prompt, which ends with a space. */
      if ( col == 0 || fb.get_cell( row, col - 1 )->is_blank() ) {
        return false;
      }
      delete_char( fb, row, col - 1 );
      move_to( fb, row, col - 1 );
      return true;
    default:
      return false;
  }
}

bool apply_key( Framebuffer& fb, const Key& key, Context& context, bool underline )
{
  const int width = fb.ds.get_width(), height = fb.ds.get_height();
  const int row = fb.ds.get_cursor_row(), col = fb.ds.get_cursor_col();
  int& goal = context.goal;
  const int old_goal = goal;
  const bool append_kill = context.last_kill, repeated_space = context.last_one_space;
  goal = -1;
  context.last_kill = false;
  context.last_one_space = key.op == Op::OneSpace;
  if ( key.op == Op::MetaX ) {
    context.kill.reset(); /* who knows what it'll run */
  }

  const Prompt prompt = active_prompt( fb );
  if ( prompt == Prompt::SingleKey ) {
    return false;
  }

  int top, bottom;
  if ( !find_window( fb, row, top, bottom ) ) {
    return prompt == Prompt::None && row > last_bar_row( fb ) && apply_in_minibuffer( fb, key, underline );
  }
  const int end = text_end( fb, row );
  if ( end < 0 || col >= width - 1 ) {
    return false;
  }

  if ( prompt == Prompt::ISearch ) {
    if ( key.op == Op::Insert || key.op == Op::Backspace || key.op == Op::PlainNewline || key.op == Op::Yank
         || key.op == Op::Capitalize || key.op == Op::Harmless || key.op == Op::Unknown ) {
      return false;
    }
    /* Anything else ends the search, and all but return then acts as usual. */
    clear_from( fb, height - 1, 0 );
    if ( key.op == Op::Newline ) {
      return true;
    }
  }

  switch ( key.op ) {
    case Op::Up:
    case Op::Down: {
      goal = old_goal >= 0 ? old_goal : col;
      const int target = row + ( key.op == Op::Up ? -1 : 1 );
      if ( target < top || target > bottom ) {
        return false; /* scrolls in text we haven't seen */
      }
      if ( key.op == Op::Down && maybe_past_end( fb, target, bottom ) ) {
        return false;
      }
      const int target_end = text_end( fb, target );
      if ( target_end < 0 || goal >= width - 1 ) {
        return false;
      }
      move_to( fb, target, std::min( goal, target_end ) );
      return true;
    }

    case Op::Left:
      if ( col > 0 ) {
        move_to( fb, row, col - 1 );
        return true;
      }
      if ( row == top || text_end( fb, row - 1 ) < 0 ) {
        return false;
      }
      if ( full_row( fb, row - 1 ) ) {
        if ( !continued( fb, row - 1 ) ) {
          return false;
        }
        move_to( fb, row - 1, width - 2 );
      } else {
        move_to( fb, row - 1, text_end( fb, row - 1 ) );
      }
      return true;

    case Op::Right:
      if ( full_row( fb, row ) ? col < width - 2 : col < end ) {
        move_to( fb, row, col + 1 );
        return true;
      }
      if ( row == bottom || ( full_row( fb, row ) && !continued( fb, row ) )
           || maybe_past_end( fb, row + 1, bottom ) ) {
        return false;
      }
      move_to( fb, row + 1, 0 );
      return true;

    case Op::LineStart: {
      int r = row;
      while ( r > top && continued( fb, r - 1 ) ) {
        r--;
      }
      move_to( fb, r, 0 );
      return true;
    }

    case Op::LineEnd: {
      int r = row;
      while ( r < bottom && continued( fb, r ) ) {
        r++;
      }
      const int e = text_end( fb, r );
      if ( e < 0 || full_row( fb, r ) ) {
        return false;
      }
      /* If we're past the visible text the line has trailing spaces. */
      move_to( fb, r, r == row ? std::max( e, col ) : e );
      return true;
    }

    case Op::Insert:
    case Op::Backspace:
    case Op::Delete:
    case Op::KillLine:
    case Op::Newline:
    case Op::PlainNewline:
    case Op::OpenLine:
    case Op::TransposeChars:
    case Op::DeleteSpace:
    case Op::JoinLine:
    case Op::Yank:
      return edit_line( fb, key, top, bottom, append_kill, context, underline );

    case Op::OneSpace:
      return !repeated_space && edit_line( fb, key, top, bottom, append_kill, context, underline );

    case Op::KillWord:
    case Op::BackwardKillWord:
    case Op::TransposeWords:
    case Op::Upcase:
    case Op::Downcase:
    case Op::Capitalize:
      return edit_words( fb, key, top, bottom, append_kill, context );

    case Op::WordLeft:
    case Op::WordRight: {
      const WordSyntax syntax( fb, bottom );
      Pos p = { row, col };
      if ( !( key.op == Op::WordLeft ? word_left( fb, top, syntax, p ) : word_right( fb, bottom, syntax, p ) ) ) {
        return false;
      }
      move_to( fb, p.row, p.col );
      return true;
    }

    case Op::Indentation: {
      Line line;
      if ( !read_line( fb, row, top, bottom, line ) ) {
        return false;
      }
      int i = 0;
      while ( i < int( line.cells.size() ) && line.cells[i].is_blank() ) {
        i++;
      }
      move_to( fb, line.first + i / ( width - 1 ), i % ( width - 1 ) );
      return true;
    }

    case Op::MetaX: {
      if ( !is_bar_row( fb, height - 2 ) ) {
        return false;
      }
      clear_from( fb, height - 1, 0 );
      const wchar_t* prompt = L"M-x ";
      for ( int c = 0; c < 4; c++ ) {
        set_cell( fb, height - 1, c, prompt[c], Renditions( 0 ) );
      }
      move_to( fb, height - 1, 4 );
      return true;
    }

    case Op::SetMark:
      return true;

    case Op::Harmless:
    case Op::Unknown:
      return false;
  }
  return false;
}

/* ---- Keyboard input ---- */

Key KeyParser::ground( unsigned char c )
{
  switch ( c ) {
    case 0x00:
      return { Op::SetMark, 0 };
    case 0x01:
      return { Op::LineStart, 0 };
    case 0x02:
      return { Op::Left, 0 };
    case 0x04:
      return { Op::Delete, 0 };
    case 0x05:
      return { Op::LineEnd, 0 };
    case 0x06:
      return { Op::Right, 0 };
    case 0x0a:
      return { Op::PlainNewline, 0 };
    case 0x0b:
      return { Op::KillLine, 0 };
    case 0x0d:
      return { Op::Newline, 0 };
    case 0x0e:
      return { Op::Down, 0 };
    case 0x0f:
      return { Op::OpenLine, 0 };
    case 0x10:
      return { Op::Up, 0 };
    case 0x14:
      return { Op::TransposeChars, 0 };
    case 0x19:
      return { Op::Yank, 0 };
    case 0x7f:
      return { Op::Backspace, 0 };

    case 0x03: /* C-c */
      state = Prefix;
      prefix = 'c';
      return { Op::Unknown, 0 };
    case 0x18: /* C-x */
      state = Prefix;
      prefix = 'x';
      return { Op::Harmless, 0 };
    case 0x11: /* C-q */
      state = Quoted;
      octal = false;
      return { Op::Harmless, 0 };
    case 0x15: /* C-u */
      starts_argument = true;
      return { Op::Harmless, 0 };

    case 0x07: /* C-g */
    case 0x09: /* TAB */
    case 0x0c: /* C-l */
    case 0x12: /* C-r */
    case 0x13: /* C-s */
    case 0x16: /* C-v */
    case 0x1f: /* C-_ */
      return { Op::Harmless, 0 };

    default:
      if ( c >= 0x20 && c < 0x7f ) {
        return { Op::Insert, wchar_t( c ) };
      }
      return { Op::Unknown, 0 };
  }
}

Key KeyParser::meta( unsigned char c )
{
  switch ( c ) {
    case 'x':
      return { Op::MetaX, 0 };
    case 'b':
      return { Op::WordLeft, 0 };
    case 'f':
      return { Op::WordRight, 0 };
    case 'd':
      return { Op::KillWord, 0 };
    case 0x7f:
      return { Op::BackwardKillWord, 0 };
    case 't':
      return { Op::TransposeWords, 0 };
    case 'u':
      return { Op::Upcase, 0 };
    case 'l':
      return { Op::Downcase, 0 };
    case 'c':
      return { Op::Capitalize, 0 };
    case 'm':
      return { Op::Indentation, 0 };
    case '\\':
      return { Op::DeleteSpace, 0 };
    case ' ':
      return { Op::OneSpace, 0 };
    case '^':
      return { Op::JoinLine, 0 };
    case 'g':
    case 's':
      state = Prefix;
      prefix = c;
      return { Op::Harmless, 0 };
    default:
      if ( ( c >= '0' && c <= '9' ) || c == '-' ) {
        starts_argument = true;
        return { Op::Harmless, 0 };
      }
      return { c && strchr( "v<>{}aeq/%;$", c ) ? Op::Harmless : Op::Unknown, 0 };
  }
}

Key KeyParser::control_sequence( unsigned char c ) const
{
  const bool modified = params == "1;5" || params == "1;3"; /* control or meta */
  if ( params.empty() || modified ) {
    switch ( c ) {
      case 'A':
        return { modified ? Op::Harmless : Op::Up, 0 };
      case 'B':
        return { modified ? Op::Harmless : Op::Down, 0 };
      case 'C':
        return { modified ? Op::WordRight : Op::Right, 0 };
      case 'D':
        return { modified ? Op::WordLeft : Op::Left, 0 };
      case 'F':
      case 'H':
        return { Op::Harmless, 0 }; /* end, home */
    }
  }
  if ( c == '~' && params == "3" ) {
    return { Op::Delete, 0 };
  }
  if ( c == '~' && ( params == "1" || params == "4" || params == "5" || params == "6" ) ) {
    return { Op::Harmless, 0 }; /* home, end, page up, page down */
  }
  return { Op::Unknown, 0 };
}

/* The key after a prefix, which might be another prefix. */
Key KeyParser::after_prefix( unsigned char c )
{
  const char was = prefix;
  auto one_of = [&]( const char* set ) { return c && strchr( set, c ); };
  state = Ground;
  if ( was == 'x' && one_of( "wvtrpna8654x\r\x0b" ) ) {
    state = Prefix;
    prefix = c == 'r' || c == 'a' ? c : '*';
  } else if ( ( was == 'r' && one_of( "sixjfwgn+ " ) ) /* these ask for a register */
              || ( was == 'a' && c == 'i' ) || ( was == 's' && c == 'h' ) ) {
    state = Prefix;
    prefix = '*';
  }
  /* C-x: evaluating, macros, repeating, and C-x DEL might change the kill
     ring. */
  if ( was == 'c' || ( was == 'x' && one_of( "\x05\x7f()ez" ) ) ) {
    return { Op::Unknown, 0 };
  }
  return { Op::Harmless, 0 };
}

bool KeyParser::parse( unsigned char c, Key& key )
{
  switch ( state ) {
    case Escape:
      if ( c == '[' || c == 'O' ) {
        state = Control_Sequence;
        params.clear();
        return false;
      }
      if ( c == 0x1b ) {
        return false;
      }
      state = Ground;
      key = in_prefix ? Key { Op::Unknown, 0 } : meta( c );
      return true;

    case Control_Sequence:
      if ( c < 0x40 || c > 0x7e ) {
        if ( params.size() < 16 ) {
          params.push_back( c );
        }
        return false;
      }
      state = Ground;
      key = in_prefix ? Key { Op::Harmless, 0 } : control_sequence( c );
      return true;

    case UTF8:
      utf8_char = ( utf8_char << 6 ) | ( c & 0x3f );
      if ( --utf8_left > 0 ) {
        return false;
      }
      state = Ground;
      key = { Op::Insert, utf8_char };
      return true;

    case Prefix:
      if ( c == 0x1b ) {
        state = Escape;
        in_prefix = true;
        return false;
      }
      key = after_prefix( c );
      return true;

    case Quoted:
      /* One character, or the octal code for one, which ends with the first
         character that isn't a digit.  If that's return it's ignored. */
      if ( c >= '0' && c <= '7' ) {
        octal = true;
        key = { Op::Harmless, 0 };
        return true;
      }
      state = Ground;
      if ( octal ? c == '\r' : c < 0x80 ) {
        key = { Op::Harmless, 0 };
        return true;
      }
      break;

    case Ground:
      break;
  }

  in_prefix = false;
  if ( c == 0x1b ) {
    state = Escape;
    return false;
  }
  if ( c >= 0xc2 && c < 0xf5 ) {
    utf8_left = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    utf8_char = c & ( 0x3f >> utf8_left );
    state = UTF8;
    return false;
  }
  key = ground( c );
  return true;
}

bool KeyParser::input( unsigned char c, Key& key )
{
  if ( c == 0x08 ) {
    c = 0x7f; /* assumes (keyboard-translate ?\C-h ?\C-?) */
  }
  starts_argument = false;
  if ( !parse( c, key ) ) {
    return false;
  }
  if ( starts_argument ) {
    argument = true;
  } else if ( argument ) {
    /* More of the argument, or a command that it changes. */
    const bool more = key.op == Op::Insert && ( ( key.ch >= L'0' && key.ch <= L'9' ) || key.ch == L'-' );
    const bool may_kill = is_kill( key.op ) || key.op == Op::MetaX || key.op == Op::Unknown
                          || key.op == Op::Delete || key.op == Op::Backspace;
    key = { may_kill ? Op::Unknown : Op::Harmless, 0 };
    argument = more || state != Ground;
  }
  return true;
}

/* ---- The engine ---- */

Engine::Engine()
  : parser(), keys(), applied( 0 ), before(), server( 1, 1 ), shown( 1, 1 ), is_active( false ),
    state_num( uint64_t( -1 ) ), echo_ack( 0 ), text_epoch( 1 ), confirmed_text_epoch( 1 ), rtt( 1000 ), underline( false )
{}

void Engine::user_byte( char c, uint64_t frame, uint64_t now )
{
  Key key;
  if ( parser.input( (unsigned char)c, key ) ) {
    add_key( key, frame, now );
    replay();
  }
}

void Engine::interrupt( uint64_t frame, uint64_t now )
{
  parser = KeyParser();
  add_key( { Op::Unknown, 0 }, frame, now );
  replay();
}

void Engine::add_key( const Key& key, uint64_t frame, uint64_t now )
{
  if ( keys.size() >= MAX_KEYS ) {
    keys.pop_front();
    before = Snapshot();
    applied = applied ? applied - 1 : 0;
  }
  PendingKey p = { key, frame, 0, 0, text_epoch, false, Snapshot() };
  keys.push_back( p );
}

void Engine::frame_sent( uint64_t frame, uint64_t now )
{
  for ( auto k = keys.rbegin(); k != keys.rend() && k->sent_at == 0; k++ ) {
    if ( k->frame <= frame ) {
      k->sent_at = now;
    }
  }
}

void Engine::update( const Framebuffer& fb, uint64_t s_state_num, uint64_t s_echo_ack, uint64_t now )
{
  const bool is_new = s_state_num != state_num || s_echo_ack != echo_ack;
  if ( is_new ) {
    server = fb;
    state_num = s_state_num;
    echo_ack = s_echo_ack;
    is_active = looks_like_emacs( server );
    for ( auto& k : keys ) {
      if ( k.frame <= echo_ack && !k.acked_at ) {
        k.acked_at = now;
      }
    }
  }

  /* Holding on to a prediction Emacs hasn't drawn yet?  Give up in time. */
  const bool overdue = applied < keys.size() && keys[applied].acked_at
                       && now - keys[applied].acked_at >= REDRAW_GRACE;
  if ( is_new || overdue ) {
    resync( now );
    drop_old_keys( now );
    replay();
  } else {
    /* Title, bell, and so on may have changed. */
    if ( keys.size() == applied ) {
      shown = fb;
    }
  }
}

/* Decide how many of the pending keys the server's screen reflects. */
void Engine::resync( uint64_t now )
{
  size_t acked = 0;
  while ( acked < keys.size() && keys[acked].acked_at ) {
    acked++;
  }

  /* The server has seen at least the acknowledged keys.  It has probably
     also seen any that had time to get there before it sent this. */
  size_t guess = acked;
  while ( guess < keys.size() && keys[guess].sent_at && now - keys[guess].sent_at > rtt + 5 ) {
    guess++;
  }

  if ( !is_active ) {
    applied = acked;
    return;
  }

  Snapshot actual;
  actual.valid = true;
  actual.row = server.ds.get_cursor_row();
  actual.col = server.ds.get_cursor_col();
  actual.text = row_text( server, actual.row );
  auto matches = [&]( size_t n ) {
    const Snapshot& s = snapshot( n );
    return s.valid && s.row == actual.row && s.col == actual.col && s.text == actual.text;
  };

  /* Best evidence: the screen is what we expected after some key. */
  size_t found = keys.size() + 1;
  for ( size_t n = acked; n <= keys.size() && ( n == acked || keys[n - 1].sent_at ); n++ ) {
    if ( matches( n )
         && ( found > keys.size()
              || std::max( n, guess ) - std::min( n, guess )
                   < std::max( found, guess ) - std::min( found, guess ) ) ) {
      found = n;
    }
  }
  if ( found > keys.size() && snapshot( acked ).valid ) {
    /* Or after a recent one, if Emacs is slow to redraw. */
    for ( size_t n = acked; n-- > 0; ) {
      if ( now - keys[n].acked_at >= REDRAW_GRACE || !keys[n].after.valid ) {
        break;
      }
      if ( matches( n ) ) {
        found = n;
        break;
      }
    }
  }

  const size_t old_applied = applied;
  if ( found <= keys.size() ) {
    applied = found;
    /* Seeing typed text where we expected it means typing is echoed. */
    if ( applied > old_applied ) {
      const PendingKey& k = keys[applied - 1];
      if ( k.key.op == Op::Insert && k.key.ch != L' ' && k.text_epoch > confirmed_text_epoch ) {
        confirmed_text_epoch = k.text_epoch;
      }
    }
  } else {
    if ( snapshot( acked ).valid ) {
      debug( "mispredicted key %d: expected (%d,%d), got (%d,%d)", acked ? int( keys[acked - 1].key.op ) : -1,
             snapshot( acked ).row, snapshot( acked ).col, actual.row, actual.col );
      for ( size_t n = std::min( old_applied, acked ); n < acked; n++ ) {
        if ( keys[n].key.op == Op::Insert && keys[n].text_epoch == text_epoch ) {
          /* Typing didn't do what we thought; stop showing it for now. */
          text_epoch++;
          for ( size_t m = acked; m < keys.size(); m++ ) {
            keys[m].text_epoch = text_epoch;
          }
          break;
        }
      }
    }
    applied = guess;
    if ( snapshot( acked ).valid ) {
      /* We don't know what went wrong, so what we'd yank may be wrong too. */
      ( applied == 0 ? before : keys[applied - 1].after ).context.kill.reset();
    }
  }
}

void Engine::drop_old_keys( uint64_t now )
{
  while ( !keys.empty() && applied > 0 && keys.front().acked_at
          && ( now - keys.front().acked_at >= REDRAW_GRACE || applied == keys.size() ) ) {
    before = keys.front().after;
    keys.pop_front();
    applied--;
  }
}

/* Work out the screen after each key the server's screen doesn't reflect. */
void Engine::replay( void )
{
  shown = server;
  if ( !is_active ) {
    for ( auto& k : keys ) {
      k.after.valid = false;
      k.after.context = Context();
    }
    before.context = Context();
    return;
  }

  Framebuffer model = server;
  Snapshot& base = applied == 0 ? before : keys[applied - 1].after;
  base.row = model.ds.get_cursor_row();
  base.col = model.ds.get_cursor_col();
  base.text = row_text( model, base.row );
  /* The goal column isn't on the screen, but we know it from the keys, even
     when a run of vertical moves scrolled and we couldn't predict it. */
  Context context = base.context;
  base.valid = true;

  bool ok = true, display = true;
  for ( size_t n = applied; n < keys.size(); n++ ) {
    PendingKey& k = keys[n];
    if ( ok && !apply_key( model, k.key, context, underline ) ) {
      ok = false;
      if ( !k.logged ) {
        debug( "can't predict key %d at (%d,%d)", int( k.key.op ), n == applied ? base.row : keys[n - 1].after.row,
               n == applied ? base.col : keys[n - 1].after.col );
        k.logged = true;
      }
    }
    k.after.valid = ok;
    if ( !ok ) {
      skip_key( context, k.key );
    }
    k.after.context = context;
    if ( !ok ) {
      if ( n + 1 < keys.size() && keys[n + 1].key.op != Op::Up && keys[n + 1].key.op != Op::Down ) {
        context.goal = -1;
      }
      continue;
    }
    k.after.row = model.ds.get_cursor_row();
    k.after.col = model.ds.get_cursor_col();
    k.after.text = row_text( model, k.after.row );
    if ( k.key.op == Op::Insert && k.text_epoch > confirmed_text_epoch ) {
      display = false;
    }
    if ( display ) {
      shown = model;
    }
  }
}

}
