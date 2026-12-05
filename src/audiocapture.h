// audiocapture.h
//
// Copyright (C) 2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

// Lock-free ring buffer of samples for one writer thread (the audio callback)
// and one reader thread. A block that does not fit is dropped and counted.
class SampleRing
{
public:
  explicit SampleRing(size_t p_Capacity)
    : m_Buf(p_Capacity + 1)
    , m_Head(0)
    , m_Tail(0)
    , m_Dropped(0)
  {
  }

  void Write(const float* p_Samples, size_t p_Count)
  {
    const size_t size = m_Buf.size();
    const size_t head = m_Head.load(std::memory_order_relaxed);
    const size_t tail = m_Tail.load(std::memory_order_acquire);
    const size_t space = (tail + size - head - 1) % size;
    if (p_Count > space)
    {
      m_Dropped.fetch_add(p_Count, std::memory_order_relaxed);
      return;
    }

    const size_t first = std::min(p_Count, size - head);
    memcpy(&m_Buf[head], p_Samples, first * sizeof(float));
    memcpy(&m_Buf[0], p_Samples + first, (p_Count - first) * sizeof(float));
    m_Head.store((head + p_Count) % size, std::memory_order_release);
  }

  size_t Read(float* p_Samples, size_t p_MaxCount)
  {
    const size_t size = m_Buf.size();
    const size_t tail = m_Tail.load(std::memory_order_relaxed);
    const size_t head = m_Head.load(std::memory_order_acquire);
    const size_t avail = (head + size - tail) % size;
    const size_t count = std::min(p_MaxCount, avail);
    const size_t first = std::min(count, size - tail);
    memcpy(p_Samples, &m_Buf[tail], first * sizeof(float));
    memcpy(p_Samples + first, &m_Buf[0], (count - first) * sizeof(float));
    m_Tail.store((tail + count) % size, std::memory_order_release);
    return count;
  }

  size_t GetDropped() const
  {
    return m_Dropped.load(std::memory_order_relaxed);
  }

private:
  std::vector<float> m_Buf;
  std::atomic<size_t> m_Head;
  std::atomic<size_t> m_Tail;
  std::atomic<size_t> m_Dropped;
};

// Captures the audio output of the computer (not the microphone) as
// interleaved float samples.
class AudioCapture
{
public:
  // Returns the capture implementation of this platform, to be deleted by
  // the caller, or NULL if the platform has none.
  static AudioCapture* Create();

  virtual ~AudioCapture() {}

  // Starts capturing all audio output, or with p_App set only the output of
  // applications matching that name. Stop() and Start() may be repeated.
  virtual bool Start(const std::string& p_App, std::string& p_Error) = 0;
  virtual void Stop() = 0;

  // Format of the samples, valid after a successful Start().
  virtual int GetSampleRate() const = 0;
  virtual int GetChannels() const = 0;

  // Reads captured samples (frames times channels) without blocking, returns
  // number of samples read. Must be called from one thread only.
  virtual size_t Read(float* p_Samples, size_t p_MaxCount) = 0;

  // Number of samples lost because Read() was not called often enough.
  virtual size_t GetDropped() const = 0;

  // True when the capture needs to be stopped and started again to carry on,
  // for example after the output device or its sample rate changed.
  virtual bool NeedsRestart() const = 0;

  // Advice to show if nothing but digital silence is received, or empty.
  virtual std::string GetSilenceHint() const = 0;
};
