// recorder.cpp
//
// Copyright (C) 2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

#include "recorder.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include "audiocapture.h"
#include "log.h"
#include "version.h"

// Sound below this peak level counts as silence (-60 dBFS)
static const float s_SilenceLevel = 0.001f;

// Silence kept before the first sound and after the last sound of a track
static const double s_LeadSec = 0.2;
static const double s_TailSec = 0.3;

// Resolution of the silence detection
static const double s_ChunkSec = 0.01;

// A request for the next file is ignored while the current file is shorter,
// so that a double key press does not leave a stray file behind
static const double s_MinSplitSec = 1.0;

// Lowest level shown by the level meter
static const double s_MeterFloorDb = -50.0;
static const int s_MeterWidth = 10;

typedef std::chrono::steady_clock Clock;

static double SecondsSince(const Clock::time_point& p_Time)
{
  return std::chrono::duration<double>(Clock::now() - p_Time).count();
}

// --- TrackSplitter ---------------------------------------------------------

TrackSplitter::TrackSplitter(int p_SampleRate, int p_Channels, double p_SplitSec, Sink* p_Sink)
  : m_Sink(p_Sink)
  , m_Channels(static_cast<size_t>(p_Channels))
  , m_ChunkFrames(std::max<size_t>(1, static_cast<size_t>(p_SampleRate * s_ChunkSec)))
  , m_SplitFrames(static_cast<size_t>(p_SampleRate * p_SplitSec))
  , m_LeadFrames(static_cast<size_t>(p_SampleRate * s_LeadSec))
  , m_TailFrames(static_cast<size_t>(p_SampleRate * s_TailSec))
  , m_Active(false)
  , m_SilentFrames(0)
{
}

void TrackSplitter::Process(const float* p_Samples, size_t p_Frames)
{
  while (p_Frames > 0)
  {
    const size_t frames = std::min(p_Frames, m_ChunkFrames);
    const size_t count = frames * m_Channels;
    bool silent = true;
    for (size_t i = 0; i < count; ++i)
    {
      if (std::fabs(p_Samples[i]) >= s_SilenceLevel)
      {
        silent = false;
        break;
      }
    }

    if (silent)
    {
      HandleSilence(p_Samples, frames);
    }
    else
    {
      HandleSound(p_Samples, frames);
    }

    p_Samples += count;
    p_Frames -= frames;
  }
}

void TrackSplitter::Idle(size_t p_Frames)
{
  if (!m_Active) return;

  m_SilentFrames += p_Frames;
  if (m_SilentFrames >= m_SplitFrames)
  {
    EndActive();
  }
}

void TrackSplitter::Flush()
{
  if (m_Active)
  {
    EndActive();
  }

  m_Held.clear();
}

void TrackSplitter::HandleSound(const float* p_Samples, size_t p_Frames)
{
  if (!m_Active)
  {
    m_Sink->BeginTrack();
    m_Active = true;
  }

  // silence held back so far was a lead-in or a pause within the track
  if (!m_Held.empty())
  {
    m_Sink->WriteTrack(m_Held.data(), m_Held.size() / m_Channels);
    m_Held.clear();
  }

  m_SilentFrames = 0;
  m_Sink->WriteTrack(p_Samples, p_Frames);
}

void TrackSplitter::HandleSilence(const float* p_Samples, size_t p_Frames)
{
  m_Held.insert(m_Held.end(), p_Samples, p_Samples + (p_Frames * m_Channels));
  if (m_Active)
  {
    m_SilentFrames += p_Frames;
    if (m_SilentFrames >= m_SplitFrames)
    {
      EndActive();
    }
  }
  else
  {
    TrimHeld(m_LeadFrames);
  }
}

void TrackSplitter::EndActive()
{
  const size_t tailFrames = std::min(m_Held.size() / m_Channels, m_TailFrames);
  if (tailFrames > 0)
  {
    m_Sink->WriteTrack(m_Held.data(), tailFrames);
  }

  m_Sink->EndTrack();
  m_Active = false;
  m_SilentFrames = 0;
  TrimHeld(m_LeadFrames);
}

void TrackSplitter::TrimHeld(size_t p_KeepFrames)
{
  const size_t keep = p_KeepFrames * m_Channels;
  if (m_Held.size() > keep)
  {
    m_Held.erase(m_Held.begin(), m_Held.end() - static_cast<std::ptrdiff_t>(keep));
  }
}

// --- Recorder --------------------------------------------------------------

Recorder::Recorder(AudioCapture* p_Capture, const RecordOptions& p_Options)
  : m_Capture(p_Capture)
  , m_Options(p_Options)
  , m_SampleRate(0)
  , m_Channels(0)
  , m_NextNumber(1)
  , m_Running(false)
  , m_StopRequested(false)
  , m_Stopping(false)
  , m_SplitRequested(false)
  , m_Failed(false)
  , m_PendingSilence(0)
  , m_ReceivedSec(0.0)
  , m_Frames(0)
  , m_LevelSum(0.0)
  , m_LevelCount(0)
  , m_AnySound(false)
{
}

Recorder::~Recorder()
{
  Stop();
}

bool Recorder::Start(std::string& p_Error)
{
  if (m_Running) return true;

  // found out now, not at the first sound when splitting into tracks
  if (access(m_Options.m_Dir.c_str(), W_OK | X_OK) != 0)
  {
    p_Error = "cannot write to directory " + m_Options.m_Dir + ": " + strerror(errno);
    return false;
  }

  if (!m_Capture->Start(m_Options.m_App, p_Error)) return false;

  m_SampleRate = m_Capture->GetSampleRate();
  m_Channels = m_Capture->GetChannels();
  m_StopRequested = false;
  m_Stopping = false;
  m_Failed = false;
  m_Splitter.reset(new TrackSplitter(m_SampleRate, m_Channels, m_Options.m_SplitSec, this));
  if (!m_Options.m_Auto)
  {
    BeginTrack();
    if (m_Failed)
    {
      m_Capture->Stop();
      p_Error = GetError();
      return false;
    }
  }

  m_Running = true;
  m_Thread = std::thread(&Recorder::WriterLoop, this);
  return true;
}

void Recorder::Stop()
{
  if (!m_Running) return;

  m_StopRequested = true;
  {
    // stop the capture first, the writer thread then drains what is left
    std::lock_guard<std::mutex> lock(m_CaptureMutex);
    m_Capture->Stop();
    m_Stopping = true;
  }

  m_Thread.join();
  m_Running = false;
}

void Recorder::Split()
{
  m_SplitRequested = true;
}

RecordStatus Recorder::GetStatus()
{
  std::lock_guard<std::mutex> lock(m_Mutex);
  RecordStatus status;
  status.m_Path = m_Path;
  status.m_Seconds = (m_SampleRate > 0) ? (static_cast<double>(m_Frames) / m_SampleRate) : 0.0;
  status.m_Level = (m_LevelCount > 0) ? static_cast<float>(std::sqrt(m_LevelSum / m_LevelCount)) : 0.0f;
  status.m_AnySound = m_AnySound;
  m_LevelSum = 0.0;
  m_LevelCount = 0;
  return status;
}

std::vector<RecordedFile> Recorder::TakeFinishedFiles()
{
  std::lock_guard<std::mutex> lock(m_Mutex);
  std::vector<RecordedFile> files;
  files.swap(m_Finished);
  return files;
}

std::vector<double> Recorder::TakeRestarts()
{
  std::lock_guard<std::mutex> lock(m_Mutex);
  std::vector<double> restarts;
  restarts.swap(m_Restarts);
  return restarts;
}

std::string Recorder::GetError()
{
  std::lock_guard<std::mutex> lock(m_Mutex);
  return m_Error;
}

bool Recorder::CreateNextFile(const std::string& p_Dir, int& p_Number, std::string& p_Path, FILE*& p_File)
{
  static const int maxNumber = 1000000;
  for (int number = std::max(p_Number, 1); number < maxNumber; ++number)
  {
    const std::string name = "namp" + std::to_string(number) + ".mp3";
    const std::string path = (p_Dir.empty() || (p_Dir == ".")) ? name : (p_Dir + "/" + name);

    // exclusive create, so that an existing file is never overwritten
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL, 0644);
    if (fd == -1)
    {
      if (errno == EEXIST) continue;

      return false;
    }

    FILE* file = fdopen(fd, "w+b");
    if (file == NULL)
    {
      close(fd);
      unlink(path.c_str());
      return false;
    }

    p_Number = number + 1;
    p_Path = path;
    p_File = file;
    return true;
  }

  errno = EEXIST;
  return false;
}

void Recorder::BeginTrack()
{
  if (m_Failed || m_Writer.IsOpen()) return;

  m_PendingSilence = 0;
  std::string path;
  FILE* file = NULL;
  if (!CreateNextFile(m_Options.m_Dir, m_NextNumber, path, file))
  {
    SetError("cannot create file in " + m_Options.m_Dir + ": " + strerror(errno));
    return;
  }

  std::string error;
  if (!m_Writer.Open(file, m_SampleRate, m_Channels, error))
  {
    unlink(path.c_str());
    SetError(error);
    return;
  }

  Log::Info("file %s begun, %d Hz, %d channels", path.c_str(), m_SampleRate, m_Channels);
  std::lock_guard<std::mutex> lock(m_Mutex);
  m_Path = path;
  m_Frames = 0;
}

void Recorder::WriteTrack(const float* p_Samples, size_t p_Frames)
{
  if (m_Failed || !m_Writer.IsOpen()) return;

  const bool ok = m_Writer.Write(p_Samples, p_Frames);
  std::string path;
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Frames = m_Writer.GetFrames();
    path = m_Path;
  }

  if (!ok)
  {
    SetError("cannot write to " + path);
  }
}

void Recorder::EndTrack()
{
  if (!m_Writer.IsOpen()) return;

  std::string path;
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    path = m_Path;
  }

  const uint64_t frames = m_Writer.GetFrames();
  const bool ok = m_Writer.Close();
  struct stat st;
  const bool hasStat = (stat(path.c_str(), &st) == 0);
  if (frames == 0)
  {
    // nothing was recorded to it
    unlink(path.c_str());
    Log::Info("file %s removed, nothing recorded", path.c_str());
  }
  else
  {
    Log::Info("file %s finished, %.2f s, %lld bytes%s", path.c_str(), static_cast<double>(frames) / m_SampleRate,
              hasStat ? static_cast<long long>(st.st_size) : 0LL, ok ? "" : ", write failed");
  }

  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (frames > 0)
    {
      RecordedFile file;
      file.m_Path = path;
      file.m_Seconds = static_cast<double>(frames) / m_SampleRate;
      file.m_Bytes = hasStat ? static_cast<uint64_t>(st.st_size) : 0;
      m_Finished.push_back(file);
    }

    m_Path.clear();
    m_Frames = 0;
  }

  if (!ok && (frames > 0))
  {
    SetError("cannot write to " + path);
  }
}

void Recorder::SetError(const std::string& p_Error)
{
  Log::Error("%s", p_Error.c_str());
  std::lock_guard<std::mutex> lock(m_Mutex);
  if (m_Error.empty())
  {
    m_Error = p_Error;
  }

  m_Failed = true;
}

void Recorder::HandleSamples(const float* p_Samples, size_t p_Frames)
{
  const size_t count = p_Frames * static_cast<size_t>(m_Channels);
  m_ReceivedSec += static_cast<double>(p_Frames) / m_SampleRate;
  double sum = 0.0;
  bool anySound = false;
  for (size_t i = 0; i < count; ++i)
  {
    sum += static_cast<double>(p_Samples[i]) * p_Samples[i];
    anySound = anySound || (p_Samples[i] != 0.0f);
  }

  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_LevelSum += sum;
    m_LevelCount += count;
    m_AnySound = m_AnySound || anySound;
  }

  if (m_SplitRequested.exchange(false) && m_Writer.IsOpen() && (m_Writer.GetFrames() > 0))
  {
    if (m_Writer.GetFrames() >= static_cast<uint64_t>(m_SampleRate * s_MinSplitSec))
    {
      Log::Info("next file requested");
      if (m_Options.m_Auto)
      {
        // ends the track, the next sound then begins the next file
        m_Splitter->Flush();
      }
      else
      {
        EndTrack();
        BeginTrack();
      }
    }
    else
    {
      Log::Info("next file requested, ignored as the file is shorter than %.0f s", s_MinSplitSec);
    }
  }

  if (m_Options.m_Auto)
  {
    m_Splitter->Process(p_Samples, p_Frames);
  }
  else
  {
    WriteTrimmed(p_Samples, p_Frames);
  }
}

// Writes the samples, leaving out digital silence (samples of exactly zero)
// before the first sound of the file and after the last. Recording can so be
// started before the playback and stopped after it. Silence in between is
// kept: it is only counted here, and written once sound follows it.
void Recorder::WriteTrimmed(const float* p_Samples, size_t p_Frames)
{
  const size_t channels = static_cast<size_t>(m_Channels);
  const size_t count = p_Frames * channels;
  size_t firstSound = 0;
  while ((firstSound < count) && (p_Samples[firstSound] == 0.0f))
  {
    ++firstSound;
  }

  if (firstSound == count)
  {
    // all silence, which only counts once the file has sound in it
    if (m_Writer.GetFrames() > 0)
    {
      m_PendingSilence += p_Frames;
    }

    return;
  }

  size_t lastSound = count - 1;
  while (p_Samples[lastSound] == 0.0f)
  {
    --lastSound;
  }

  const size_t firstFrame = firstSound / channels;
  const size_t endFrame = (lastSound / channels) + 1;
  if (m_Writer.GetFrames() > 0)
  {
    // the silence since the previous sound was a pause, not the end
    static const size_t chunkFrames = 4096;
    const std::vector<float> silence(chunkFrames * channels, 0.0f);
    uint64_t silentFrames = m_PendingSilence + firstFrame;
    while ((silentFrames > 0) && !m_Failed)
    {
      const size_t frames = static_cast<size_t>(std::min<uint64_t>(silentFrames, chunkFrames));
      WriteTrack(silence.data(), frames);
      silentFrames -= frames;
    }
  }

  WriteTrack(p_Samples + (firstFrame * channels), endFrame - firstFrame);
  m_PendingSilence = p_Frames - endFrame;
}

bool Recorder::RestartCapture()
{
  std::lock_guard<std::mutex> lock(m_CaptureMutex);
  if (m_StopRequested) return false;

  Log::Info("restarting capture");
  const Clock::time_point restartTime = Clock::now();
  m_Capture->Stop();

  // keep what was captured up to the stop
  std::vector<float> buf(8192);
  size_t count = 0;
  while ((count = m_Capture->Read(buf.data(), buf.size())) > 0)
  {
    HandleSamples(buf.data(), count / static_cast<size_t>(m_Channels));
  }

  {
    std::lock_guard<std::mutex> statusLock(m_Mutex);
    m_Restarts.push_back(m_Writer.IsOpen() ? (static_cast<double>(m_Writer.GetFrames()) / m_SampleRate) : -1.0);
  }

  // the device may need a moment to settle after a change
  std::string error;
  bool started = false;
  for (int attempt = 0; (attempt < 15) && !m_StopRequested; ++attempt)
  {
    started = m_Capture->Start(m_Options.m_App, error);
    if (started) break;

    Log::Warning("capture start attempt %d failed: %s", attempt + 1, error.c_str());
    usleep(200000);
  }

  if (!started)
  {
    if (!m_StopRequested)
    {
      SetError("capture stopped: " + error);
    }

    return false;
  }

  const bool isFormatChanged =
    (m_Capture->GetSampleRate() != m_SampleRate) || (m_Capture->GetChannels() != m_Channels);
  Log::Info("capture restarted in %.0f ms, %d Hz, %d channels%s", SecondsSince(restartTime) * 1000.0,
            m_Capture->GetSampleRate(), m_Capture->GetChannels(),
            isFormatChanged ? ", format changed, carrying on in next file" : "");
  if (isFormatChanged)
  {
    // a file has one format, carry on in the next file
    if (m_Options.m_Auto)
    {
      m_Splitter->Flush();
    }
    else
    {
      EndTrack();
    }

    {
      std::lock_guard<std::mutex> statusLock(m_Mutex);
      m_SampleRate = m_Capture->GetSampleRate();
      m_Channels = m_Capture->GetChannels();
    }

    m_Splitter.reset(new TrackSplitter(m_SampleRate, m_Channels, m_Options.m_SplitSec, this));
    if (!m_Options.m_Auto)
    {
      BeginTrack();
    }
  }

  return true;
}

void Recorder::WriterLoop()
{
  std::vector<float> buf(8192);
  const Clock::time_point startTime = Clock::now();
  Clock::time_point idleMark = Clock::now();
  Clock::time_point lastSamples = Clock::now();
  bool isStalled = false;
  while (true)
  {
    // read the flag before the samples: once the flag is set the capture has
    // stopped, and an empty read then means that everything is written
    const bool stopping = m_Stopping;
    const size_t count = m_Capture->Read(buf.data(), buf.size());
    if (count > 0)
    {
      if (isStalled)
      {
        Log::Info("samples received again after %.1f s without", SecondsSince(lastSamples));
        isStalled = false;
      }

      HandleSamples(buf.data(), count / static_cast<size_t>(m_Channels));
      idleMark = Clock::now();
      lastSamples = idleMark;
      continue;
    }

    if (stopping) break;

    if (m_Capture->NeedsRestart() && !m_Failed)
    {
      if (!RestartCapture())
      {
        // stopping or failed, either way Stop() comes next
        usleep(10000);
      }

      idleMark = Clock::now();
      continue;
    }

    if (!isStalled && (SecondsSince(lastSamples) > 1.0))
    {
      Log::Warning("no samples received for 1 s");
      isStalled = true;
    }

    // no samples at all also counts as silence
    const double idleSec = SecondsSince(idleMark);
    if (m_Options.m_Auto && (idleSec > 0.3))
    {
      m_Splitter->Idle(static_cast<size_t>(idleSec * m_SampleRate));
      idleMark = Clock::now();
    }

    usleep(10000);
  }

  if (m_Options.m_Auto)
  {
    m_Splitter->Flush();
  }

  EndTrack();
  Log::Info("recording stopped, received %.2f s of samples in %.2f s, %.2f s lost to a full buffer",
            m_ReceivedSec, SecondsSince(startTime),
            static_cast<double>(m_Capture->GetDropped()) / std::max(1, m_SampleRate * m_Channels));
}

// --- Command line interface ------------------------------------------------

static volatile sig_atomic_t s_Signal = 0;

static void SignalHandler(int p_Signal)
{
  s_Signal = p_Signal;
}

// Reads single key presses without echo while it exists. Ctrl-C still raises
// SIGINT, which is handled as a request to stop.
class KeyInput
{
public:
  KeyInput()
    : m_IsTerminal(isatty(STDIN_FILENO) != 0)
    , m_IsRaw(false)
  {
    if (m_IsTerminal && (tcgetattr(STDIN_FILENO, &m_OrgTermios) != 0))
    {
      m_IsTerminal = false;
    }

    SetRaw(true);
  }

  ~KeyInput()
  {
    SetRaw(false);
  }

  bool IsTerminal() const { return m_IsTerminal; }

  void SetRaw(bool p_Raw)
  {
    if (!m_IsTerminal || (p_Raw == m_IsRaw)) return;

    struct termios tio = m_OrgTermios;
    if (p_Raw)
    {
      tio.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
      tio.c_iflag &= ~static_cast<tcflag_t>(IXON);
      tio.c_cc[VMIN] = 1;
      tio.c_cc[VTIME] = 0;
    }

    tcsetattr(STDIN_FILENO, TCSANOW, &tio);
    m_IsRaw = p_Raw;
  }

  void Discard()
  {
    if (m_IsTerminal)
    {
      tcflush(STDIN_FILENO, TCIFLUSH);
    }
  }

  // Waits up to the timeout for a key, returns it, 0 if there was none or -1
  // at end of input.
  int Read(int p_TimeoutMs)
  {
    if (!m_IsTerminal)
    {
      usleep(static_cast<useconds_t>(p_TimeoutMs) * 1000);
      return 0;
    }

    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    struct timeval tv;
    tv.tv_sec = p_TimeoutMs / 1000;
    tv.tv_usec = (p_TimeoutMs % 1000) * 1000;
    if (select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) <= 0) return 0;

    unsigned char ch = 0;
    const ssize_t len = read(STDIN_FILENO, &ch, 1);
    if (len == 1) return ch;

    return ((len == 0) || (errno != EINTR)) ? -1 : 0;
  }

private:
  bool m_IsTerminal;
  bool m_IsRaw;
  struct termios m_OrgTermios;
};

static std::string BaseName(const std::string& p_Path)
{
  const size_t pos = p_Path.rfind('/');
  return (pos == std::string::npos) ? p_Path : p_Path.substr(pos + 1);
}

static std::string ShellQuote(const std::string& p_Str)
{
  std::string quoted = "'";
  for (size_t i = 0; i < p_Str.size(); ++i)
  {
    if (p_Str[i] == '\'')
    {
      quoted += "'\\''";
    }
    else
    {
      quoted += p_Str[i];
    }
  }

  return quoted + "'";
}

static std::string FormatTime(double p_Seconds, bool p_Padded)
{
  const long total = static_cast<long>(p_Seconds);
  const long hours = total / 3600;
  const long mins = (total / 60) % 60;
  const long secs = total % 60;
  char str[32];
  if (p_Padded)
  {
    snprintf(str, sizeof(str), "%02ld:%02ld:%02ld", hours, mins, secs);
  }
  else if (hours > 0)
  {
    snprintf(str, sizeof(str), "%ld:%02ld:%02ld", hours, mins, secs);
  }
  else
  {
    snprintf(str, sizeof(str), "%ld:%02ld", mins, secs);
  }

  return str;
}

static std::string FormatFile(const RecordedFile& p_File)
{
  char str[64];
  if (p_File.m_Bytes < 1000000)
  {
    snprintf(str, sizeof(str), " (%s, %d kB)", FormatTime(p_File.m_Seconds, false).c_str(),
             static_cast<int>(p_File.m_Bytes / 1000));
  }
  else
  {
    snprintf(str, sizeof(str), " (%s, %.1f MB)", FormatTime(p_File.m_Seconds, false).c_str(),
             static_cast<double>(p_File.m_Bytes) / 1000000.0);
  }

  return BaseName(p_File.m_Path) + str;
}

static std::string FormatMeter(float p_Level)
{
  const double db = (p_Level > 0.0f) ? (20.0 * std::log10(p_Level)) : -1000.0;
  const double part = (db - s_MeterFloorDb) / -s_MeterFloorDb;
  const int filled = std::max(0, std::min(s_MeterWidth, static_cast<int>(std::lround(part * s_MeterWidth))));
  return "[" + std::string(static_cast<size_t>(filled), '#') +
    std::string(static_cast<size_t>(s_MeterWidth - filled), '-') + "]";
}

static bool HasProgram(const std::string& p_Name)
{
  const char* pathEnv = getenv("PATH");
  if (pathEnv == NULL) return false;

  const std::string paths = pathEnv;
  size_t start = 0;
  while (start <= paths.size())
  {
    size_t end = paths.find(':', start);
    if (end == std::string::npos)
    {
      end = paths.size();
    }

    const std::string dir = paths.substr(start, end - start);
    if (!dir.empty() && (access((dir + "/" + p_Name).c_str(), X_OK) == 0)) return true;

    start = end + 1;
  }

  return false;
}

// Status line and messages on the terminal. The status line is redrawn in
// place, with a line of key help below it.
class RecordView
{
public:
  explicit RecordView(const std::string& p_Hint)
    : m_IsTerminal(isatty(STDOUT_FILENO) != 0)
    , m_Hint(p_Hint)
    , m_HasStatus(false)
  {
  }

  bool IsTerminal() const { return m_IsTerminal; }

  // Prints a line of its own, above the status line.
  void Message(const std::string& p_Message)
  {
    Clear();
    printf("%s\n", p_Message.c_str());
    fflush(stdout);
  }

  void Status(const std::string& p_Status)
  {
    if (!m_IsTerminal)
    {
      // without a terminal, print only when the text changes
      if (p_Status != m_LastStatus)
      {
        printf("%s\n", p_Status.c_str());
        fflush(stdout);
        m_LastStatus = p_Status;
      }

      return;
    }

    printf("\r\033[K%s\n\033[K%s\033[A\r", Fit(p_Status).c_str(), Fit(m_Hint).c_str());
    fflush(stdout);
    m_HasStatus = true;
  }

  // Removes the status line and the key help.
  void Clear()
  {
    if (!m_HasStatus) return;

    printf("\r\033[K\n\033[K\033[A\r");
    fflush(stdout);
    m_HasStatus = false;
  }

private:
  static std::string Fit(const std::string& p_Str)
  {
    struct winsize ws;
    size_t width = 80;
    if ((ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) && (ws.ws_col > 1))
    {
      width = ws.ws_col;
    }

    return p_Str.substr(0, width - 1);
  }

private:
  bool m_IsTerminal;
  std::string m_Hint;
  bool m_HasStatus;
  std::string m_LastStatus;
};

// Waits for one of the keys in p_Keys (lower case), returns it. Enter and
// Ctrl-C give p_Default.
static char PromptKey(KeyInput& p_KeyInput, const std::string& p_Prompt, const std::string& p_Keys, char p_Default)
{
  printf("%s ", p_Prompt.c_str());
  fflush(stdout);
  p_KeyInput.Discard();
  char choice = 0;
  while (choice == 0)
  {
    if (s_Signal != 0)
    {
      choice = p_Default;
      break;
    }

    const int key = p_KeyInput.Read(100);
    if ((key == -1) || (key == '\n') || (key == '\r'))
    {
      choice = p_Default;
    }
    else if ((key > 0) && (p_Keys.find(static_cast<char>(tolower(key))) != std::string::npos))
    {
      choice = static_cast<char>(tolower(key));
    }
  }

  printf("%c\n", choice);
  fflush(stdout);
  return choice;
}

// Identifies and renames the file using idntag, returns the new path or an
// empty string if it was not identified.
static std::string Identify(const std::string& p_Path)
{
  const std::string cmd = "idntag -d -r -R '%r %o' " + ShellQuote(p_Path) + " 2>/dev/null";
  FILE* pipe = popen(cmd.c_str(), "r");
  if (pipe == NULL) return "";

  std::string output;
  char buf[1024];
  size_t len = 0;
  while ((len = fread(buf, 1, sizeof(buf), pipe)) > 0)
  {
    output.append(buf, len);
  }

  pclose(pipe);

  // the report is the last line
  while (!output.empty() && ((output[output.size() - 1] == '\n') || (output[output.size() - 1] == '\r')))
  {
    output.erase(output.size() - 1);
  }

  const size_t pos = output.rfind('\n');
  const std::string report = (pos == std::string::npos) ? output : output.substr(pos + 1);
  static const std::string pass = "PASS ";
  if (report.compare(0, pass.size(), pass) != 0) return "";

  return report.substr(pass.size());
}

static void IdentifyFiles(KeyInput& p_KeyInput, const std::vector<RecordedFile>& p_Files)
{
  std::vector<std::string> unidentified;
  for (size_t i = 0; (i < p_Files.size()) && (s_Signal == 0); ++i)
  {
    const std::string& path = p_Files[i].m_Path;
    printf("identifying %s ...", BaseName(path).c_str());
    fflush(stdout);
    const std::string newPath = Identify(path);
    printf("\r\033[K");
    if (newPath.empty())
    {
      printf("%s not identified, kept\n", BaseName(path).c_str());
      unidentified.push_back(path);
    }
    else if (newPath == path)
    {
      printf("%s identified, name kept\n", BaseName(path).c_str());
    }
    else
    {
      printf("%s -> %s\n", BaseName(path).c_str(), BaseName(newPath).c_str());
    }

    fflush(stdout);
  }

  if (unidentified.empty() || (s_Signal != 0)) return;

  // let the tags be entered by hand instead
  if (PromptKey(p_KeyInput, "[e]dit tags and rename, [k]eep?", "ek", 'k') != 'e') return;

  std::string cmd = "idntag -e -r";
  for (size_t i = 0; i < unidentified.size(); ++i)
  {
    cmd += " " + ShellQuote(unidentified[i]);
  }

  p_KeyInput.SetRaw(false);
  const int rv = system(cmd.c_str());
  (void)rv;
  p_KeyInput.SetRaw(true);
}

static void ShowRecordHelp()
{
  printf("Usage: namp -r [--auto [SECS]] [--app NAME]\n"
         "\n"
         "Records the audio output of the computer to namp1.mp3 in the current\n"
         "directory, or the lowest free number.\n"
         "\n"
         "   --auto [SECS]  start at first sound and split on silence, one\n"
         "                  file per track; SECS is the length of silence\n"
         "                  that ends a track (default 0.5)\n"
         "   --app NAME     record only the application NAME (macOS)\n");
}

int Recorder::Main(int p_Argc, char* p_Argv[])
{
  RecordOptions options;
  for (int i = 2; i < p_Argc; ++i)
  {
    const std::string arg = p_Argv[i];
    if (arg == "--auto")
    {
      options.m_Auto = true;

      // optional length of the silence that ends a track
      if ((i + 1) < p_Argc)
      {
        char* end = NULL;
        const double splitSec = strtod(p_Argv[i + 1], &end);
        if ((end != p_Argv[i + 1]) && (*end == '\0'))
        {
          if (!((splitSec >= 0.1) && (splitSec <= 60.0)))
          {
            fprintf(stderr, "invalid silence length: %s (0.1 - 60 seconds)\n", p_Argv[i + 1]);
            return 1;
          }

          options.m_SplitSec = splitSec;
          ++i;
        }
      }
    }
    else if ((arg == "--app") && ((i + 1) < p_Argc) && (p_Argv[i + 1][0] != '\0'))
    {
      options.m_App = p_Argv[++i];
    }
    else if ((arg == "-h") || (arg == "--help"))
    {
      ShowRecordHelp();
      return 0;
    }
    else
    {
      fprintf(stderr, "invalid record option: %s\n\n", arg.c_str());
      ShowRecordHelp();
      return 1;
    }
  }

  Log::SetPath("/tmp/namp-record.log");
  Log::Info("namp v" VERSION " record, auto %d, split %.1f s, app \"%s\"", options.m_Auto ? 1 : 0,
            options.m_SplitSec, options.m_App.c_str());

  std::unique_ptr<AudioCapture> capture(AudioCapture::Create());
  if (!capture)
  {
    fprintf(stderr, "recording is not supported on this platform\n");
    return 1;
  }

  // stop on these signals instead of dying, so that the file gets finished
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SignalHandler;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
  sigaction(SIGQUIT, &sa, NULL);

  Recorder recorder(capture.get(), options);
  std::string error;
  if (!recorder.Start(error))
  {
    Log::Error("cannot record: %s", error.c_str());
    fprintf(stderr, "cannot record: %s\n", error.c_str());
    return 1;
  }

  KeyInput keyInput;
  RecordView view(keyInput.IsTerminal() ? "(Enter to stop, Space next file)" : "(Ctrl-C to stop)");
  std::vector<RecordedFile> files;
  const Clock::time_point startTime = Clock::now();
  bool isHintShown = false;
  bool isStopKey = false;
  while ((s_Signal == 0) && !recorder.IsFailed() && !isStopKey)
  {
    const int key = keyInput.Read(100);
    if ((key == -1) || (key == '\n') || (key == '\r'))
    {
      isStopKey = true;
    }
    else if (key == ' ')
    {
      recorder.Split();
    }

    const std::vector<double> restarts = recorder.TakeRestarts();
    for (size_t i = 0; i < restarts.size(); ++i)
    {
      view.Message("warning: sound output changed" +
                   ((restarts[i] >= 0.0) ? (" at " + FormatTime(restarts[i], true)) : std::string()) +
                   ", possible gap in recording");
    }

    const std::vector<RecordedFile> finished = recorder.TakeFinishedFiles();
    for (size_t i = 0; i < finished.size(); ++i)
    {
      view.Message("saved: " + FormatFile(finished[i]));
      files.push_back(finished[i]);
    }

    const RecordStatus status = recorder.GetStatus();
    if (!isHintShown && !status.m_AnySound && (SecondsSince(startTime) > 5.0))
    {
      const std::string hint = capture->GetSilenceHint();
      if (!hint.empty())
      {
        view.Message(hint);
      }

      isHintShown = true;
    }

    if (view.IsTerminal())
    {
      const std::string meter = "   " + FormatMeter(status.m_Level);
      view.Status(status.m_Path.empty()
                  ? ("waiting for sound" + meter)
                  : ("recording to " + BaseName(status.m_Path) + "   " + FormatTime(status.m_Seconds, true) + meter));
    }
    else
    {
      view.Status(status.m_Path.empty() ? "waiting for sound" : ("recording to " + BaseName(status.m_Path)));
    }
  }

  Log::Info("stopping, %s", isStopKey ? "key pressed" : (recorder.IsFailed() ? "recording failed"
                                                               : ("signal " + std::to_string(s_Signal)).c_str()));
  recorder.Stop();
  view.Clear();

  const std::vector<RecordedFile> finished = recorder.TakeFinishedFiles();
  for (size_t i = 0; i < finished.size(); ++i)
  {
    printf("stopped: %s\n", FormatFile(finished[i]).c_str());
    files.push_back(finished[i]);
  }

  if (files.empty())
  {
    printf("stopped: nothing recorded\n");
  }
  else if (finished.empty())
  {
    printf("stopped\n");
  }

  const size_t dropped = capture->GetDropped();
  if (dropped > 0)
  {
    printf("warning: %.1f s of sound was lost, the computer was too busy\n",
           static_cast<double>(dropped) / (capture->GetSampleRate() * capture->GetChannels()));
  }

  int rv = 0;
  if (recorder.IsFailed())
  {
    fprintf(stderr, "recording failed: %s\n", recorder.GetError().c_str());
    rv = 1;
  }

  fflush(stdout);

  // a stop by Ctrl-C still gets the prompt, other signals mean leave now
  const bool isInteractive = keyInput.IsTerminal() && view.IsTerminal() && ((s_Signal == 0) || (s_Signal == SIGINT));
  if (files.empty() || !isInteractive) return rv;

  s_Signal = 0;
  const bool hasIdntag = HasProgram("idntag");
  const std::string subject = (files.size() > 1) ? (std::to_string(files.size()) + " files: ") : "";
  const char choice = hasIdntag
    ? PromptKey(keyInput, subject + "[i]dentify and rename, [k]eep, [d]elete?", "ikd", 'k')
    : PromptKey(keyInput, subject + "[k]eep, [d]elete?", "kd", 'k');
  if (choice == 'i')
  {
    IdentifyFiles(keyInput, files);
  }
  else if (choice == 'd')
  {
    for (size_t i = 0; i < files.size(); ++i)
    {
      if (unlink(files[i].m_Path.c_str()) == 0)
      {
        printf("deleted: %s\n", BaseName(files[i].m_Path).c_str());
      }
      else
      {
        printf("cannot delete %s: %s\n", BaseName(files[i].m_Path).c_str(), strerror(errno));
      }
    }
  }

  return rv;
}
