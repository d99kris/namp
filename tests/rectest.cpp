// rectest.cpp
//
// Copyright (C) 2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

// Tests of the parts of recording that need no sound hardware.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include <lame/lame.h>

#include "audiocapture.h"
#include "log.h"
#include "mp3writer.h"
#include "recorder.h"

static int s_Failures = 0;

#define CHECK(cond) \
  do \
  { \
    if (!(cond)) \
    { \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
      ++s_Failures; \
    } \
  } while (0)

#define CHECK_NEAR(val, exp, tol) \
  do \
  { \
    const double checkVal = static_cast<double>(val); \
    const double checkExp = static_cast<double>(exp); \
    if (std::fabs(checkVal - checkExp) > static_cast<double>(tol)) \
    { \
      printf("%s:%d: failed: %s is %g, expected %g\n", __FILE__, __LINE__, #val, checkVal, checkExp); \
      ++s_Failures; \
    } \
  } while (0)

// --- Helpers ---------------------------------------------------------------

static const double s_Pi = 3.14159265358979323846;

static std::vector<float> Tone(int p_SampleRate, int p_Channels, double p_Seconds, float p_Amplitude = 0.5f)
{
  const size_t frames = static_cast<size_t>(p_SampleRate * p_Seconds);
  std::vector<float> samples(frames * static_cast<size_t>(p_Channels));
  for (size_t i = 0; i < frames; ++i)
  {
    const float value = p_Amplitude * static_cast<float>(std::sin(2.0 * s_Pi * 440.0 * i / p_SampleRate));
    for (int ch = 0; ch < p_Channels; ++ch)
    {
      samples[(i * static_cast<size_t>(p_Channels)) + static_cast<size_t>(ch)] = value;
    }
  }

  return samples;
}

static std::vector<float> Silence(int p_SampleRate, int p_Channels, double p_Seconds)
{
  return std::vector<float>(static_cast<size_t>(p_SampleRate * p_Seconds) * static_cast<size_t>(p_Channels), 0.0f);
}

static std::string MakeTempDir()
{
  char path[] = "/tmp/namptest.XXXXXX";
  const char* dir = mkdtemp(path);
  return (dir != NULL) ? dir : "";
}

static bool Exists(const std::string& p_Path)
{
  struct stat st;
  return (stat(p_Path.c_str(), &st) == 0);
}

static std::string ReadFile(const std::string& p_Path)
{
  std::string data;
  FILE* file = fopen(p_Path.c_str(), "rb");
  if (file == NULL) return data;

  char buf[4096];
  size_t len = 0;
  while ((len = fread(buf, 1, sizeof(buf), file)) > 0)
  {
    data.append(buf, len);
  }

  fclose(file);
  return data;
}

static void WriteFile(const std::string& p_Path, const std::string& p_Data)
{
  FILE* file = fopen(p_Path.c_str(), "wb");
  if (file == NULL) return;

  fwrite(p_Data.data(), 1, p_Data.size(), file);
  fclose(file);
}

static void RemoveDir(const std::string& p_Dir)
{
  if (p_Dir.compare(0, 14, "/tmp/namptest.") != 0) return;

  const int rv = system(("rm -rf '" + p_Dir + "'").c_str());
  (void)rv;
}

struct Decoded
{
  Decoded() : m_SampleRate(0), m_Channels(0), m_Frames(0), m_Rms(0.0) {}

  int m_SampleRate;
  int m_Channels;
  size_t m_Frames;
  double m_Rms;
};

// Decodes an mp3 file with the decoder of libmp3lame.
static Decoded DecodeFile(const std::string& p_Path)
{
  Decoded decoded;
  std::string data = ReadFile(p_Path);
  if (data.empty()) return decoded;

  hip_t hip = hip_decode_init();
  std::vector<short> left(100000);
  std::vector<short> right(100000);
  mp3data_struct header;
  memset(&header, 0, sizeof(header));
  double sum = 0.0;
  size_t pos = 0;
  while (true)
  {
    const size_t len = std::min<size_t>(4096, data.size() - pos);
    int samples = hip_decode1_headers(hip, reinterpret_cast<unsigned char*>(&data[0]) + pos, len, left.data(),
                                      right.data(), &header);
    pos += len;
    while (samples > 0)
    {
      for (int i = 0; i < samples; ++i)
      {
        sum += (left[static_cast<size_t>(i)] / 32768.0) * (left[static_cast<size_t>(i)] / 32768.0);
      }

      decoded.m_Frames += static_cast<size_t>(samples);
      samples = hip_decode1_headers(hip, NULL, 0, left.data(), right.data(), &header);
    }

    if ((samples < 0) || ((len == 0) && (samples == 0))) break;
  }

  hip_decode_exit(hip);
  decoded.m_SampleRate = header.samplerate;
  decoded.m_Channels = header.stereo;
  decoded.m_Rms = (decoded.m_Frames > 0) ? std::sqrt(sum / decoded.m_Frames) : 0.0;
  return decoded;
}

// Capture that delivers the samples it is fed. A change of sample rate is
// seen by the recorder as a capture that needs a restart.
class FakeCapture : public AudioCapture
{
public:
  FakeCapture(int p_SampleRate, int p_Channels)
    : m_SampleRate(p_SampleRate)
    , m_NextSampleRate(p_SampleRate)
    , m_Channels(p_Channels)
    , m_Starts(0)
    , m_EmptyReads(0)
  {
  }

  void Feed(const std::vector<float>& p_Samples)
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_Samples.insert(m_Samples.end(), p_Samples.begin(), p_Samples.end());
  }

  void SetNextSampleRate(int p_SampleRate)
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_NextSampleRate = p_SampleRate;
  }

  // Waits for the recorder to have read everything, restarted if needed, and
  // handled the last samples: it has then come back for more twice.
  bool WaitIdle()
  {
    long emptyReads = -1;
    for (int i = 0; i < 3000; ++i)
    {
      {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Samples.empty() && (m_NextSampleRate == m_SampleRate))
        {
          if (emptyReads == -1)
          {
            emptyReads = m_EmptyReads;
          }
          else if (m_EmptyReads >= (emptyReads + 2))
          {
            return true;
          }
        }
        else
        {
          emptyReads = -1;
        }
      }

      usleep(5000);
    }

    return false;
  }

  int GetStarts()
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Starts;
  }

  virtual bool Start(const std::string&, std::string&)
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_SampleRate = m_NextSampleRate;
    ++m_Starts;
    return true;
  }

  virtual void Stop() {}

  virtual int GetSampleRate() const { return m_SampleRate; }
  virtual int GetChannels() const { return m_Channels; }

  virtual size_t Read(float* p_Samples, size_t p_MaxCount)
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    const size_t count = std::min(p_MaxCount, m_Samples.size());
    if (count == 0)
    {
      ++m_EmptyReads;
    }

    std::copy(m_Samples.begin(), m_Samples.begin() + static_cast<std::ptrdiff_t>(count), p_Samples);
    m_Samples.erase(m_Samples.begin(), m_Samples.begin() + static_cast<std::ptrdiff_t>(count));
    return count;
  }

  virtual size_t GetDropped() const { return 0; }

  virtual bool NeedsRestart() const
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    return (m_NextSampleRate != m_SampleRate);
  }

  virtual std::string GetSilenceHint() const { return ""; }

private:
  mutable std::mutex m_Mutex;
  std::deque<float> m_Samples;
  int m_SampleRate;
  int m_NextSampleRate;
  int m_Channels;
  int m_Starts;
  long m_EmptyReads;
};

// --- Tests -----------------------------------------------------------------

static void TestSampleRing()
{
  SampleRing ring(8);
  const float in[6] = { 1, 2, 3, 4, 5, 6 };
  float out[8] = { 0 };
  ring.Write(in, 6);
  CHECK(ring.Read(out, 4) == 4);
  CHECK((out[0] == 1) && (out[3] == 4));

  // wraps around the end of the buffer
  ring.Write(in, 6);
  CHECK(ring.Read(out, 8) == 8);
  CHECK((out[0] == 5) && (out[1] == 6) && (out[2] == 1) && (out[7] == 6));
  CHECK(ring.Read(out, 8) == 0);

  // a block that does not fit is dropped whole
  ring.Write(in, 6);
  ring.Write(in, 6);
  CHECK(ring.GetDropped() == 6);
  CHECK(ring.Read(out, 8) == 6);
}

static void TestCreateNextFile()
{
  const std::string dir = MakeTempDir();
  CHECK(!dir.empty());

  // existing files are skipped and left as they are
  WriteFile(dir + "/namp1.mp3", "keep me");
  WriteFile(dir + "/namp3.mp3", "me too");

  int number = 1;
  std::string path;
  FILE* file = NULL;
  CHECK(Recorder::CreateNextFile(dir, number, path, file));
  CHECK(path == (dir + "/namp2.mp3"));
  CHECK(number == 3);
  fclose(file);

  CHECK(Recorder::CreateNextFile(dir, number, path, file));
  CHECK(path == (dir + "/namp4.mp3"));
  CHECK(number == 5);
  fclose(file);

  CHECK(ReadFile(dir + "/namp1.mp3") == "keep me");
  CHECK(ReadFile(dir + "/namp3.mp3") == "me too");

  // a new session takes the lowest free number
  unlink((dir + "/namp2.mp3").c_str());
  number = 1;
  CHECK(Recorder::CreateNextFile(dir, number, path, file));
  CHECK(path == (dir + "/namp2.mp3"));
  fclose(file);

  // the current directory gives a plain file name
  CHECK(chdir(dir.c_str()) == 0);
  number = 5;
  CHECK(Recorder::CreateNextFile(".", number, path, file));
  CHECK(path == "namp5.mp3");
  fclose(file);
  CHECK(chdir("/") == 0);

  number = 1;
  CHECK(!Recorder::CreateNextFile(dir + "/missing", number, path, file));

  RemoveDir(dir);
}

class TrackLog : public TrackSplitter::Sink
{
public:
  TrackLog() : m_IsOpen(false) {}

  virtual void BeginTrack()
  {
    CHECK(!m_IsOpen);
    m_IsOpen = true;
    m_Frames.push_back(0);
    m_SoundFrames.push_back(0);
  }

  virtual void WriteTrack(const float* p_Samples, size_t p_Frames)
  {
    CHECK(m_IsOpen);
    if (!m_IsOpen) return;

    m_Frames.back() += p_Frames;
    for (size_t i = 0; i < p_Frames; ++i)
    {
      if (p_Samples[i * 2] != 0.0f)
      {
        ++m_SoundFrames.back();
      }
    }
  }

  virtual void EndTrack()
  {
    CHECK(m_IsOpen);
    m_IsOpen = false;
  }

  bool m_IsOpen;
  std::vector<size_t> m_Frames;
  std::vector<size_t> m_SoundFrames;
};

static void FeedInBlocks(TrackSplitter& p_Splitter, const std::vector<float>& p_Samples, size_t p_BlockFrames)
{
  const size_t frames = p_Samples.size() / 2;
  for (size_t pos = 0; pos < frames; pos += p_BlockFrames)
  {
    p_Splitter.Process(&p_Samples[pos * 2], std::min(p_BlockFrames, frames - pos));
  }
}

static void TestTrackSplitter()
{
  const int rate = 44100;
  const double tol = 0.03 * rate;

  {
    // two tracks, the second with a pause too short to split on
    TrackLog log;
    TrackSplitter splitter(rate, 2, 2.0, &log);
    FeedInBlocks(splitter, Silence(rate, 2, 1.0), 512);
    CHECK(log.m_Frames.empty());
    FeedInBlocks(splitter, Tone(rate, 2, 3.0), 512);
    CHECK(splitter.IsActive());
    FeedInBlocks(splitter, Silence(rate, 2, 3.0), 512);
    CHECK(!splitter.IsActive());
    FeedInBlocks(splitter, Tone(rate, 2, 2.0), 512);
    FeedInBlocks(splitter, Silence(rate, 2, 1.0), 512);
    CHECK(splitter.IsActive());
    FeedInBlocks(splitter, Tone(rate, 2, 1.0), 512);
    FeedInBlocks(splitter, Silence(rate, 2, 1.0), 512);
    splitter.Flush();
    CHECK(!log.m_IsOpen);
    CHECK(log.m_Frames.size() == 2);
    if (log.m_Frames.size() == 2)
    {
      // lead 0.2 s, sound, tail 0.3 s
      CHECK_NEAR(log.m_Frames[0], (0.2 + 3.0 + 0.3) * rate, tol);
      CHECK_NEAR(log.m_SoundFrames[0], 3.0 * rate, tol);
      CHECK_NEAR(log.m_Frames[1], (0.2 + 2.0 + 1.0 + 1.0 + 0.3) * rate, tol);
      CHECK_NEAR(log.m_SoundFrames[1], 3.0 * rate, tol);
    }
  }

  {
    // sound below the silence level does not start a track
    TrackLog log;
    TrackSplitter splitter(rate, 2, 2.0, &log);
    FeedInBlocks(splitter, Tone(rate, 2, 1.0, 0.0005f), 512);
    splitter.Flush();
    CHECK(log.m_Frames.empty());
  }

  {
    // a stream that stops delivering samples ends the track as well
    TrackLog log;
    TrackSplitter splitter(rate, 2, 2.0, &log);
    FeedInBlocks(splitter, Tone(rate, 2, 1.0), 512);
    splitter.Idle(static_cast<size_t>(rate));
    CHECK(splitter.IsActive());
    splitter.Idle(static_cast<size_t>(rate * 1.5));
    CHECK(!splitter.IsActive());
    CHECK(log.m_Frames.size() == 1);
    CHECK(!log.m_IsOpen);
  }

  {
    // one large block gives the same result as many small
    TrackLog log;
    TrackSplitter splitter(rate, 2, 2.0, &log);
    std::vector<float> samples = Tone(rate, 2, 1.0);
    const std::vector<float> silence = Silence(rate, 2, 2.5);
    const std::vector<float> tone = Tone(rate, 2, 1.5);
    samples.insert(samples.end(), silence.begin(), silence.end());
    samples.insert(samples.end(), tone.begin(), tone.end());
    splitter.Process(samples.data(), samples.size() / 2);
    splitter.Flush();
    CHECK(log.m_Frames.size() == 2);
    if (log.m_Frames.size() == 2)
    {
      CHECK_NEAR(log.m_Frames[0], (1.0 + 0.3) * rate, tol);
      CHECK_NEAR(log.m_Frames[1], (0.2 + 1.5) * rate, tol);
    }
  }

  {
    // the length of silence that splits is a setting
    TrackLog log;
    TrackSplitter splitter(rate, 2, 0.5, &log);
    FeedInBlocks(splitter, Tone(rate, 2, 1.0), 512);
    FeedInBlocks(splitter, Silence(rate, 2, 0.4), 512);
    FeedInBlocks(splitter, Tone(rate, 2, 1.0), 512);
    FeedInBlocks(splitter, Silence(rate, 2, 0.7), 512);
    FeedInBlocks(splitter, Tone(rate, 2, 1.0), 512);
    splitter.Flush();
    CHECK(log.m_Frames.size() == 2);
    if (log.m_Frames.size() == 2)
    {
      CHECK_NEAR(log.m_Frames[0], (1.0 + 0.4 + 1.0 + 0.3) * rate, tol);
      CHECK_NEAR(log.m_Frames[1], (0.2 + 1.0) * rate, tol);
    }
  }
}

static void TestMp3Writer()
{
  const std::string dir = MakeTempDir();

  const int rates[] = { 44100, 48000 };
  for (int channels = 1; channels <= 2; ++channels)
  {
    for (size_t r = 0; r < (sizeof(rates) / sizeof(rates[0])); ++r)
    {
      const int rate = rates[r];
      const std::string path = dir + "/tone" + std::to_string(channels) + "_" + std::to_string(rate) + ".mp3";
      const std::vector<float> tone = Tone(rate, channels, 3.0);
      const size_t frames = tone.size() / static_cast<size_t>(channels);

      Mp3Writer writer;
      std::string error;
      CHECK(writer.Open(fopen(path.c_str(), "w+b"), rate, channels, error));
      CHECK(writer.IsOpen());

      // odd block sizes, as a capture would deliver them
      for (size_t pos = 0; pos < frames; pos += 1000)
      {
        CHECK(writer.Write(&tone[pos * static_cast<size_t>(channels)], std::min<size_t>(1000, frames - pos)));
      }

      CHECK(writer.GetFrames() == frames);
      CHECK(writer.Close());
      CHECK(!writer.IsOpen());

      // the VBR header is in the first frame
      const std::string data = ReadFile(path);
      CHECK(data.size() > 10000);
      CHECK(data.substr(0, 400).find("Xing") != std::string::npos);
      CHECK(data.substr(0, 400).find("LAME") != std::string::npos);

      // about 190 kbit/s is the upper end, a plain tone needs much less
      CHECK((data.size() * 8.0 / 3.0) < 260000.0);

      const Decoded decoded = DecodeFile(path);
      CHECK(decoded.m_SampleRate == rate);
      CHECK(decoded.m_Channels == channels);

      // the decoder adds the encoder delay and the padding of the last frame
      CHECK(decoded.m_Frames >= frames);
      CHECK(decoded.m_Frames <= (frames + (3 * 1152)));
      CHECK_NEAR(decoded.m_Rms, 0.5 / std::sqrt(2.0), 0.02);
    }
  }

  {
    // a rate above those of mp3 is converted by the encoder
    const std::string path = dir + "/tone96000.mp3";
    const std::vector<float> tone = Tone(96000, 2, 2.0);
    Mp3Writer writer;
    std::string error;
    CHECK(writer.Open(fopen(path.c_str(), "w+b"), 96000, 2, error));
    CHECK(writer.Write(tone.data(), tone.size() / 2));
    CHECK(writer.Close());
    const Decoded decoded = DecodeFile(path);
    CHECK(decoded.m_SampleRate == 48000);
    CHECK_NEAR(static_cast<double>(decoded.m_Frames) / 48000.0, 2.0, 0.1);
    CHECK_NEAR(decoded.m_Rms, 0.5 / std::sqrt(2.0), 0.02);
  }

  {
    Mp3Writer writer;
    std::string error;
    const std::string path = dir + "/bad.mp3";
    CHECK(!writer.Open(fopen(path.c_str(), "w+b"), 44100, 6, error));
    CHECK(!error.empty());
    CHECK(!writer.IsOpen());
    CHECK(!writer.Write(NULL, 0));
  }

  RemoveDir(dir);
}

static void TestRecorder()
{
  const int rate = 44100;

  {
    // plain recording, split on request
    const std::string dir = MakeTempDir();
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = dir;
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(recorder.Start(error));
    capture.Feed(Tone(rate, 2, 2.0));
    capture.Feed(Silence(rate, 2, 3.0));
    CHECK(capture.WaitIdle());
    RecordStatus status = recorder.GetStatus();
    CHECK(status.m_Path == (dir + "/namp1.mp3"));

    // the silence is not written unless sound follows it
    CHECK_NEAR(status.m_Seconds, 2.0, 0.01);
    CHECK(status.m_AnySound);
    CHECK(status.m_Level > 0.1f);
    CHECK(recorder.TakeFinishedFiles().empty());

    recorder.Split();
    capture.Feed(Tone(rate, 2, 1.5));
    CHECK(capture.WaitIdle());
    std::vector<RecordedFile> files = recorder.TakeFinishedFiles();
    CHECK(files.size() == 1);
    if (files.size() == 1)
    {
      CHECK(files[0].m_Path == (dir + "/namp1.mp3"));
      CHECK_NEAR(files[0].m_Seconds, 2.0, 0.01);
      CHECK(files[0].m_Bytes > 10000);
    }

    recorder.Stop();
    files = recorder.TakeFinishedFiles();
    CHECK(files.size() == 1);
    if (files.size() == 1)
    {
      CHECK(files[0].m_Path == (dir + "/namp2.mp3"));
      CHECK_NEAR(files[0].m_Seconds, 1.5, 0.01);
      const Decoded decoded = DecodeFile(files[0].m_Path);
      CHECK(decoded.m_SampleRate == rate);
      CHECK_NEAR(static_cast<double>(decoded.m_Frames) / rate, 1.5, 0.1);
    }

    CHECK(!recorder.IsFailed());
    RemoveDir(dir);
  }

  {
    // a split request is ignored while the file is shorter than a second
    const std::string dir = MakeTempDir();
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = dir;
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(recorder.Start(error));
    capture.Feed(Tone(rate, 2, 2.0));
    CHECK(capture.WaitIdle());
    recorder.Split();
    capture.Feed(Tone(rate, 2, 0.5));
    CHECK(capture.WaitIdle());
    recorder.Split();
    capture.Feed(Tone(rate, 2, 1.0));
    CHECK(capture.WaitIdle());
    CHECK(recorder.GetStatus().m_Path == (dir + "/namp2.mp3"));
    recorder.Split();
    capture.Feed(Tone(rate, 2, 0.5));
    CHECK(capture.WaitIdle());
    recorder.Stop();
    const std::vector<RecordedFile> files = recorder.TakeFinishedFiles();
    CHECK(files.size() == 3);
    if (files.size() == 3)
    {
      CHECK_NEAR(files[0].m_Seconds, 2.0, 0.01);
      CHECK_NEAR(files[1].m_Seconds, 1.5, 0.01);
      CHECK_NEAR(files[2].m_Seconds, 0.5, 0.01);
      CHECK(files[2].m_Path == (dir + "/namp3.mp3"));
    }

    CHECK(!Exists(dir + "/namp4.mp3"));
    CHECK(!recorder.IsFailed());
    RemoveDir(dir);
  }

  {
    // digital silence is left out at the start and the end, kept in between
    const std::string dir = MakeTempDir();
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = dir;
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(recorder.Start(error));
    capture.Feed(Silence(rate, 2, 1.0));
    CHECK(capture.WaitIdle());
    CHECK_NEAR(recorder.GetStatus().m_Seconds, 0.0, 0.001);
    capture.Feed(Tone(rate, 2, 1.0));
    capture.Feed(Silence(rate, 2, 2.0));
    capture.Feed(Tone(rate, 2, 1.0));
    CHECK(capture.WaitIdle());
    CHECK_NEAR(recorder.GetStatus().m_Seconds, 4.0, 0.01);

    // sound however faint is not silence
    capture.Feed(Silence(rate, 2, 0.5));
    capture.Feed(Tone(rate, 2, 0.5, 0.00001f));
    capture.Feed(Silence(rate, 2, 1.5));
    CHECK(capture.WaitIdle());
    recorder.Stop();
    const std::vector<RecordedFile> files = recorder.TakeFinishedFiles();
    CHECK(files.size() == 1);
    if (files.size() == 1)
    {
      CHECK_NEAR(files[0].m_Seconds, 5.0, 0.01);

      // the pause is in the file: half of it is the two tones
      const Decoded decoded = DecodeFile(files[0].m_Path);
      CHECK_NEAR(static_cast<double>(decoded.m_Frames) / rate, 5.0, 0.1);
      CHECK_NEAR(decoded.m_Rms, (0.5 / std::sqrt(2.0)) * std::sqrt(2.0 / 5.0), 0.02);
    }

    RemoveDir(dir);
  }

  {
    // only silence leaves no file behind
    const std::string dir = MakeTempDir();
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = dir;
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(recorder.Start(error));
    capture.Feed(Silence(rate, 2, 2.0));
    CHECK(capture.WaitIdle());
    recorder.Stop();
    CHECK(recorder.TakeFinishedFiles().empty());
    CHECK(!Exists(dir + "/namp1.mp3"));
    RemoveDir(dir);
  }

  {
    // nothing captured leaves no file behind
    const std::string dir = MakeTempDir();
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = dir;
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(recorder.Start(error));
    CHECK(Exists(dir + "/namp1.mp3"));
    recorder.Stop();
    CHECK(recorder.TakeFinishedFiles().empty());
    CHECK(!Exists(dir + "/namp1.mp3"));
    RemoveDir(dir);
  }

  {
    // one file per track, none while there is only silence
    const std::string dir = MakeTempDir();
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = dir;
    options.m_Auto = true;
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(recorder.Start(error));
    capture.Feed(Silence(rate, 2, 1.0));
    CHECK(capture.WaitIdle());
    CHECK(recorder.GetStatus().m_Path.empty());
    CHECK(!recorder.GetStatus().m_AnySound);
    CHECK(!Exists(dir + "/namp1.mp3"));

    capture.Feed(Tone(rate, 2, 2.0));
    capture.Feed(Silence(rate, 2, 3.0));
    capture.Feed(Tone(rate, 2, 1.0));
    capture.Feed(Silence(rate, 2, 0.2));
    CHECK(capture.WaitIdle());
    CHECK(recorder.GetStatus().m_Path == (dir + "/namp2.mp3"));
    recorder.Stop();
    const std::vector<RecordedFile> files = recorder.TakeFinishedFiles();
    CHECK(files.size() == 2);
    if (files.size() == 2)
    {
      CHECK(files[0].m_Path == (dir + "/namp1.mp3"));
      CHECK_NEAR(files[0].m_Seconds, 0.2 + 2.0 + 0.3, 0.03);
      CHECK(files[1].m_Path == (dir + "/namp2.mp3"));
      CHECK_NEAR(files[1].m_Seconds, 0.2 + 1.0 + 0.2, 0.03);
    }

    RemoveDir(dir);
  }

  {
    // with one file per track a split request ends the track: in a pause it
    // leaves no file of silence behind, during sound the next file follows
    const std::string dir = MakeTempDir();
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = dir;
    options.m_Auto = true;
    options.m_SplitSec = 2.0;
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(recorder.Start(error));
    capture.Feed(Tone(rate, 2, 2.0));
    capture.Feed(Silence(rate, 2, 0.5));
    CHECK(capture.WaitIdle());
    CHECK(recorder.GetStatus().m_Path == (dir + "/namp1.mp3"));
    recorder.Split();
    capture.Feed(Silence(rate, 2, 3.0));
    CHECK(capture.WaitIdle());
    CHECK(recorder.GetStatus().m_Path.empty());
    CHECK(!Exists(dir + "/namp2.mp3"));

    capture.Feed(Tone(rate, 2, 2.0));
    CHECK(capture.WaitIdle());
    recorder.Split();
    capture.Feed(Tone(rate, 2, 1.5));
    CHECK(capture.WaitIdle());
    CHECK(recorder.GetStatus().m_Path == (dir + "/namp3.mp3"));
    recorder.Stop();
    const std::vector<RecordedFile> files = recorder.TakeFinishedFiles();
    CHECK(files.size() == 3);
    if (files.size() == 3)
    {
      CHECK_NEAR(files[0].m_Seconds, 2.0 + 0.3, 0.03);
      CHECK_NEAR(files[1].m_Seconds, 0.2 + 2.0, 0.03);
      CHECK_NEAR(files[2].m_Seconds, 1.5, 0.03);
    }

    CHECK(!Exists(dir + "/namp4.mp3"));
    CHECK(!recorder.IsFailed());
    RemoveDir(dir);
  }

  {
    // a change of sample rate carries on in the next file
    const std::string dir = MakeTempDir();
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = dir;
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(recorder.Start(error));
    capture.Feed(Tone(rate, 2, 1.0));
    CHECK(capture.WaitIdle());
    CHECK(recorder.TakeRestarts().empty());
    capture.SetNextSampleRate(48000);
    CHECK(capture.WaitIdle());
    CHECK(capture.GetStarts() == 2);

    // the restart is reported, with where in the file it happened
    const std::vector<double> restarts = recorder.TakeRestarts();
    CHECK(restarts.size() == 1);
    if (restarts.size() == 1)
    {
      CHECK_NEAR(restarts[0], 1.0, 0.01);
    }
    capture.Feed(Tone(48000, 2, 2.0));
    CHECK(capture.WaitIdle());
    recorder.Stop();
    const std::vector<RecordedFile> files = recorder.TakeFinishedFiles();
    CHECK(files.size() == 2);
    if (files.size() == 2)
    {
      CHECK_NEAR(files[0].m_Seconds, 1.0, 0.01);
      CHECK(DecodeFile(files[0].m_Path).m_SampleRate == rate);
      CHECK_NEAR(files[1].m_Seconds, 2.0, 0.01);
      CHECK(DecodeFile(files[1].m_Path).m_SampleRate == 48000);
    }

    CHECK(!recorder.IsFailed());
    RemoveDir(dir);
  }

  for (int isAuto = 0; isAuto <= 1; ++isAuto)
  {
    // a directory that cannot be written to is reported at once
    FakeCapture capture(rate, 2);
    RecordOptions options;
    options.m_Dir = "/tmp/namptest.missing/dir";
    options.m_Auto = (isAuto == 1);
    Recorder recorder(&capture, options);
    std::string error;
    CHECK(!recorder.Start(error));
    CHECK(!error.empty());
    CHECK(capture.GetStarts() == 0);
  }
}

int main()
{
  Log::SetPath("/tmp/namptest.log");

  TestSampleRing();
  TestCreateNextFile();
  TestTrackSplitter();
  TestMp3Writer();
  TestRecorder();

  if (s_Failures > 0)
  {
    printf("%d check(s) failed\n", s_Failures);
    return 1;
  }

  printf("all checks passed\n");
  return 0;
}
