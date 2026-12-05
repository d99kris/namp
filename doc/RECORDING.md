Recording
=========
namp can record the audio output of the computer, that is what any application
(for example a browser tab) is playing, to an mp3 file:

    namp --record

The recording is written to `namp1.mp3` in the current directory, or to the
lowest free number (`namp2.mp3`, ...) if that file exists. An existing file is
never overwritten. While recording, a status line shows the file, the elapsed
time and a level meter, so that silence is visible at once:

    recording to namp1.mp3   00:03:12   [#####-----]
    (Enter to stop, Space next file)

Recording Commands:

    ENTER             stop recording
    SPACE             finish the file and carry on in the next one

Silence before the first sound and after the last is left out of the file, so
recording may be started before the playback and stopped after it. Only
complete (digital) silence counts, and pauses during the recording are kept.

When stopped, namp asks what to do with the recording:

    stopped: namp1.mp3 (3:12, 4.4 MB)
    [i]dentify and rename, [k]eep, [d]elete? i
    namp1.mp3 -> Artist_Name-Track_Name.mp3

Identify uses [idntag](https://github.com/d99kris/idntag) to identify the
audio, tag the file and rename it, and is only offered if idntag is installed.
A recording that is not identified keeps its numbered name, and its tags may
then be entered by hand instead. After recording several files, the choice
applies to all of them.

Options
-------
The following options may be given after `--record`:

    --auto [SECS]     start a file at the first sound and end it after half
                      a second of silence, or SECS seconds if specified,
                      giving one file per track; the silence in between is
                      not recorded
    --app NAME        record only the application NAME (macOS), for example
                      namp -r --app chrome; a name matching no application
                      lists the ones available

Good to Know
------------
The files are VBR mp3 of about 190 kbit/s (same as `lame -V2`).

- Only audio output is recorded, never the microphone. The output device and
  its volume are not changed, and playback stays audible.
- The volume set in the playing application (for example the volume slider of
  a video page) affects the recorded level. On macOS the system volume does
  not. On Linux the output volume may affect it as well, and a muted output
  may give a silent recording, depending on the output device.
- Recording takes as long as the playback does, and what is played has usually
  been compressed once already, so the mp3 is a second lossy encoding.
- Changing the output device while recording, for example plugging in
  headphones, is handled but may leave a short gap in the recording.
- Everything played is recorded, also notification sounds. Use `--app` or
  turn on Do Not Disturb to keep them out.
- With `--auto`, tracks that follow each other without silence end up in the
  same file, and a track with a silent passage is split in two. Specify a
  longer silence, for example `--auto 2`, if tracks get split.
- namp is a general recorder: it captures whatever plays. What gets recorded
  and how the recording is used is up to the person running it.

macOS
-----
Recording requires macOS 14.2 or later. The first time, macOS asks whether the
terminal application may record system audio. If that was declined the
recording is silent; allow it under System Settings > Privacy & Security >
Screen & System Audio Recording > System Audio Recording Only.

Linux
-----
Recording uses the monitor source of the default output device of PulseAudio,
or of PipeWire through its PulseAudio interface (pipewire-pulse).

Building without Recording
--------------------------
Recording is the only part of namp that needs libmp3lame (`lame` /
`libmp3lame-dev`), and on Linux libpulse (`libpulse-dev`). If they are not
installed namp is built without recording, which the cmake output reports as
`Recording: OFF`. It can also be switched off with
`cmake -DHAS_RECORDING=OFF ..`.
