namp
====

| **Linux** | **Mac** |
|-----------|---------|
| [![Linux](https://github.com/d99kris/namp/workflows/Linux/badge.svg)](https://github.com/d99kris/namp/actions?query=workflow%3ALinux) | [![macOS](https://github.com/d99kris/namp/workflows/macOS/badge.svg)](https://github.com/d99kris/namp/actions?query=workflow%3AmacOS) |

namp is a terminal-based audio player for Linux and macOS, implemented in
C++ / Qt. For systems that do not have Qt available, a lite version of namp,
[namp-lite](https://github.com/d99kris/namp-lite) (Linux only), is available.

<p align="center">
  <img alt="screenshot namp" src="res/namp-screenshot.png" width="738"><br>
  <sub>namp with the pastel-blue theme, see <a href="https://github.com/d99kris/namp/wiki/Themes">Themes</a> for more.</sub>
</p>

Features
--------
- Play local audio files and entire directories
- Search playlist and enqueue tracks to play next
- CD+G karaoke playback using .cdg sidecar files
- Lyrics from .lrc files, embedded tags or LRCLIB
- Real-time spectrum analyzer visualization
- Mouse control and Winamp-style key bindings
- Edit track tags using the external tool idntag
- Last.fm scrobbling with status indicator
- Record system audio output to mp3
- Shuffle and sequential playback modes
- Customizable color themes

Usage
=====
Usage:

    namp OPTION
    namp PATH...

Command-line Options:

    -c, --clear       clear lyrics cache and exit
    -h, --help        display this help and exit
    -r, --record      record the audio output of the system
    -s, --setup       setup last.fm scrobbling account
    -t, --theme [TH]  install or select color theme
    -v, --version     output version information and exit
    PATH              file or directory to add to playlist

Command-line Examples:

    namp ~/Music      play all files in ~/Music
    namp hello.mp3    play hello.mp3
    namp -r           record system audio output to ./namp1.mp3
    namp -t default   install the default color theme

Interactive Commands:

    z                 previous track
    x                 play
    c                 pause
    v                 stop
    b                 next track
    q,ESC             quit
    /,j               find
    up,+              volume up
    down,-            volume down
    left              skip/fast backward
    right             skip/fast forward
    home              playlist top
    end               playlist end
    pgup              playlist previous page
    pgdn              playlist next page
    ENTER             play selected track
    TAB               toggle main window / playlist focus
    a                 toggle spectrum analyzer
    d                 toggle show folder names
    e                 enqueue selected track
    E                 unenqueue selected track
    f                 toggle fullscreen (lyrics/cdg)
    k                 toggle CDG karaoke window
    l                 toggle lyrics view
    L                 refetch lyrics (bypass cache)
    s                 toggle shuffle on/off
    t                 external tag editor
    w                 toggle lyrics window / terminal lyrics
    ,                 lyrics font smaller
    .                 lyrics font larger
    ;                 lyrics font reset

Scrobble Indicators:

    _                 now playing sent to last.fm
    ^                 scrobbled to last.fm
    ~                 not scrobbled (missing artist/title tags)
    !                 scrobbling failed

Themes
======
The colors of namp can be customized, and namp comes with a set of bundled
color themes that can be installed using `namp --theme`. See
[Themes](doc/THEMES.md) for details.

Recording
=========
namp can record the audio output of the computer, that is what any application
is playing, to an mp3 file using `namp --record`.
See [Recording](doc/RECORDING.md) for details.

Supported Platforms
===================
namp is primarily developed and tested on macOS, but basic functionality should
work on Linux as well. The current version has been tested on:

- macOS Sequoia 15.8
- Ubuntu 26.04 LTS

Linux
=====

**Dependencies Ubuntu 20.04**

    sudo apt install libncursesw5-dev libtag1-dev libmp3lame-dev libpulse-dev cmake qtmultimedia5-dev libqt5multimedia5-plugins ubuntu-restricted-extras

**Dependencies Ubuntu 22.04 onwards**

    sudo apt install cmake libncursesw5-dev libtag1-dev libmp3lame-dev libpulse-dev qt6-base-dev qt6-multimedia-dev gstreamer1.0-pulseaudio ubuntu-restricted-extras

**Source**

    git clone https://github.com/d99kris/namp && cd namp

**Build**

    mkdir -p build && cd build && cmake .. && make -s

**Install**

    sudo make -s install

macOS
=====

**Dependencies**

    brew install cmake ncurses taglib lame gnu-sed
    brew install qt

**Source**

    git clone https://github.com/d99kris/namp && cd namp

**Build**

    mkdir -p build && cd build && cmake .. && make -s

**Install**

    make -s install

External Tools
==============
Using the external tag editor, and identifying recordings, requires
[idntag](https://github.com/d99kris/idntag) to be installed on the system.

License
=======
namp is distributed under the GPLv2 license. See the LICENSE file.

Keywords
========
command line, console-based, linux, macos, mp3 player, music player, ncurses,
terminal-based.
