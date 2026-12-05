// recorder.h
//
// Copyright (C) 2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "mp3writer.h"

class AudioCapture;

// Splits a stream of samples into tracks separated by silence. A track begins
// at the first sound and ends when the silence has lasted long enough; the
// silence between tracks is left out, apart from a short lead and tail.
class TrackSplitter
{
public:
  class Sink
  {
  public:
    virtual ~Sink() {}
    virtual void BeginTrack() = 0;
    virtual void WriteTrack(const float* p_Samples, size_t p_Frames) = 0;
    virtual void EndTrack() = 0;
  };

  // p_SplitSec is the length of silence that ends a track.
  TrackSplitter(int p_SampleRate, int p_Channels, double p_SplitSec, Sink* p_Sink);

  void Process(const float* p_Samples, size_t p_Frames);

  // Accounts for time during which no samples arrived at all.
  void Idle(size_t p_Frames);

  // Ends the track in progress, if any.
  void Flush();

  bool IsActive() const { return m_Active; }

private:
  void HandleSound(const float* p_Samples, size_t p_Frames);
  void HandleSilence(const float* p_Samples, size_t p_Frames);
  void EndActive();
  void TrimHeld(size_t p_KeepFrames);

private:
  Sink* m_Sink;
  size_t m_Channels;
  size_t m_ChunkFrames;
  size_t m_SplitFrames;
  size_t m_LeadFrames;
  size_t m_TailFrames;
  bool m_Active;
  size_t m_SilentFrames;
  std::vector<float> m_Held;
};

struct RecordOptions
{
  RecordOptions() : m_Auto(false), m_SplitSec(0.5), m_Dir(".") {}

  bool m_Auto;        // start at first sound, one file per track
  double m_SplitSec;  // silence that ends a track, when m_Auto is set
  std::string m_App;  // record only this application, all output if empty
  std::string m_Dir;  // directory to write files to
};

struct RecordedFile
{
  std::string m_Path;
  double m_Seconds;
  uint64_t m_Bytes;
};

struct RecordStatus
{
  std::string m_Path;  // file being written, empty while waiting for sound
  double m_Seconds;    // length of that file so far
  float m_Level;       // rms level, 0.0 - 1.0, since the previous status
  bool m_AnySound;     // false as long as only digital silence was received
};

// Records captured audio to numbered mp3 files, namp1.mp3 and onwards.
class Recorder : private TrackSplitter::Sink
{
public:
  Recorder(AudioCapture* p_Capture, const RecordOptions& p_Options);
  virtual ~Recorder();

  bool Start(std::string& p_Error);
  void Stop();

  // Finishes the current file and carries on in the next one.
  void Split();

  RecordStatus GetStatus();

  // Returns the files finished since the previous call.
  std::vector<RecordedFile> TakeFinishedFiles();

  // Returns where the capture had to be restarted since the previous call,
  // for example after a change of output device: seconds into the file being
  // written, or -1 if there was none. The recording may have a gap there.
  std::vector<double> TakeRestarts();

  bool IsFailed() const { return m_Failed; }
  std::string GetError();

  // Handles "namp -r [--auto] [--app NAME]", returns exit code.
  static int Main(int p_Argc, char* p_Argv[]);

  // Creates the file namp<N>.mp3 with the lowest free N from p_Number and up,
  // never touching an existing file, and sets p_Number to the one after.
  static bool CreateNextFile(const std::string& p_Dir, int& p_Number, std::string& p_Path, FILE*& p_File);

private:
  virtual void BeginTrack();
  virtual void WriteTrack(const float* p_Samples, size_t p_Frames);
  virtual void EndTrack();

  void WriterLoop();
  void HandleSamples(const float* p_Samples, size_t p_Frames);
  void WriteTrimmed(const float* p_Samples, size_t p_Frames);
  bool RestartCapture();
  void SetError(const std::string& p_Error);

private:
  AudioCapture* m_Capture;
  RecordOptions m_Options;
  int m_SampleRate;
  int m_Channels;
  int m_NextNumber;

  std::thread m_Thread;
  bool m_Running;
  std::mutex m_CaptureMutex;
  std::atomic<bool> m_StopRequested;
  std::atomic<bool> m_Stopping;
  std::atomic<bool> m_SplitRequested;
  std::atomic<bool> m_Failed;

  // used by the writer thread only
  Mp3Writer m_Writer;
  std::unique_ptr<TrackSplitter> m_Splitter;
  uint64_t m_PendingSilence;
  double m_ReceivedSec;

  // shared with the caller's thread
  std::mutex m_Mutex;
  std::string m_Path;
  uint64_t m_Frames;
  double m_LevelSum;
  uint64_t m_LevelCount;
  bool m_AnySound;
  std::vector<RecordedFile> m_Finished;
  std::vector<double> m_Restarts;
  std::string m_Error;
};
