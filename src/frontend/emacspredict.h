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

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "src/terminal/terminalframebuffer.h"

/* Local prediction for a terminal Emacs.

   Keys the server hasn't processed yet are kept in a list.  Whenever a new
   screen arrives we work out how many of those keys it already reflects, and
   replay the rest on a copy of it.  There is no other state to get out of
   step: a key we can't predict only stops the replay until the server has
   handled it, and with nothing in flight we show exactly the server's
   screen. */
namespace EmacsPredict {

using Terminal::Framebuffer;

/* A full-width row drawn entirely in a highlighted face, as Emacs draws a
   mode line (inverse video on 8/16 color terminals, a grey background on
   256 color ones). */
bool is_bar_row( const Framebuffer& fb, int row );

/* Does this look like Emacs: a mode line with a minibuffer below it? */
bool looks_like_emacs( const Framebuffer& fb );

/* If row is a text row of an Emacs window (not the minibuffer), set top and
   bottom to the first and last text rows of that window. */
bool find_window( const Framebuffer& fb, int row, int& top, int& bottom );

enum class Op
{
  Up,
  Down,
  Left,
  Right,
  LineStart,
  LineEnd,
  Insert,
  Backspace,
  Delete,
  KillLine,
  Newline,
  MetaX,
  SetMark,
  WordLeft,
  WordRight,
  Indentation,    /* M-m */
  TransposeChars, /* C-t */
  TransposeWords, /* M-t */
  KillWord,
  BackwardKillWord,
  Upcase,
  Downcase,
  Capitalize,
  OpenLine,     /* C-o */
  PlainNewline, /* C-j */
  DeleteSpace,  /* M-\\ */
  OneSpace,     /* M-SPC */
  JoinLine,     /* M-^ */
  Yank,
  Harmless, /* can't predict, but doesn't change the kill ring */
  Unknown   /* can't predict */
};

struct Key
{
  Op op;
  wchar_t ch;
};

/* Text as lines of cells: n lines have n-1 newlines between them. */
using Text = std::vector<std::vector<Terminal::Cell>>;

/* What Emacs remembers from one key to the next. */
struct Context
{
  int goal;                         /* goal column for runs of vertical moves, or -1 */
  bool last_kill;                   /* would another kill add to this one? */
  bool last_one_space;              /* a second M-SPC does something else */
  std::shared_ptr<const Text> kill; /* what C-y would insert, if we know */
  Context() : goal( -1 ), last_kill( false ), last_one_space( false ), kill() {}
};

/* Apply a key to fb the way Emacs would.  If underline is set, underline
   typed text.  Returns false, leaving fb in an unspecified state, if we
   can't tell what Emacs would do. */
bool apply_key( Framebuffer& fb, const Key& key, Context& context, bool underline );

/* Turns bytes from the keyboard into keys. */
class KeyParser
{
private:
  enum
  {
    Ground,
    Escape,
    Control_Sequence,
    Prefix, /* the next key is part of a command, like C-x */
    Quoted, /* after C-q */
    UTF8
  } state;
  char prefix;          /* which prefix, when in Prefix */
  bool in_prefix;       /* Escape or Control_Sequence came after a prefix */
  bool octal;           /* Quoted has seen a digit */
  bool argument;        /* in a prefix argument: C-u or M-digit */
  bool starts_argument; /* the key just parsed was one of those */
  std::string params;
  int utf8_left;
  wchar_t utf8_char;

  Key ground( unsigned char c );
  Key meta( unsigned char c );
  Key control_sequence( unsigned char c ) const;
  Key after_prefix( unsigned char c );
  bool parse( unsigned char c, Key& key );

public:
  KeyParser()
    : state( Ground ), prefix( 0 ), in_prefix( false ), octal( false ), argument( false ), starts_argument( false ),
      params(), utf8_left( 0 ), utf8_char( 0 )
  {}
  /* Returns true if c completed a key. */
  bool input( unsigned char c, Key& key );
};

class Engine
{
private:
  struct Snapshot
  {
    bool valid;
    int row, col;
    Context context;
    std::string text; /* of the cursor's row */
    Snapshot() : valid( false ), row( 0 ), col( 0 ), context(), text() {}
  };

  struct PendingKey
  {
    Key key;
    uint64_t frame;    /* client state that carries this key to the server */
    uint64_t sent_at;  /* 0 if not sent yet */
    uint64_t acked_at; /* 0 if not acked yet */
    uint64_t text_epoch;
    bool logged;
    Snapshot after; /* what we expect once Emacs has handled this key */
  };

  KeyParser parser;
  std::deque<PendingKey> keys;
  size_t applied;  /* how many of keys the server's screen already reflects */
  Snapshot before; /* expected state before keys.front() */

  Framebuffer server; /* latest screen from the server */
  Framebuffer shown;  /* server plus displayable predictions */
  bool is_active;
  uint64_t state_num, echo_ack;

  /* If typing turns out not to do what we thought (a read-only buffer, say)
     stop showing it until we've seen the server echo some.  Until then we do
     show it, which includes the first characters of a password typed into
     Emacs. */
  uint64_t text_epoch, confirmed_text_epoch;

  uint64_t rtt;
  bool underline; /* mark unconfirmed typing */

  void add_key( const Key& key, uint64_t frame, uint64_t now );
  void resync( uint64_t now );
  void replay( void );
  void drop_old_keys( uint64_t now );
  const Snapshot& snapshot( size_t n ) const { return n == 0 ? before : keys[n - 1].after; }

public:
  Engine();

  void user_byte( char c, uint64_t frame, uint64_t now );
  /* Something we can't model went to the server: a paste, or a resize. */
  void interrupt( uint64_t frame, uint64_t now );
  void set_underline( bool s_underline ) { underline = s_underline; }
  void set_rtt( uint64_t s_rtt ) { rtt = s_rtt; }
  void frame_sent( uint64_t frame, uint64_t now );
  void update( const Framebuffer& fb, uint64_t s_state_num, uint64_t s_echo_ack, uint64_t now );

  /* Is Emacs on the screen? */
  bool active( void ) const { return is_active; }
  void apply( Framebuffer& fb ) const { fb = shown; }
  /* Do we need to be called again soon even if nothing happens? */
  bool waiting( void ) const { return is_active && !keys.empty(); }
};

}

#endif
