// audiocapture_mac.mm
//
// Copyright (C) 2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

// Captures audio output using a Core Audio process tap (macOS 14.2 and later),
// read through a private aggregate device that contains the tap. The output
// device and its volume are left alone, and no microphone is involved.

#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>

#if __has_include(<CoreAudio/AudioHardwareTapping.h>) && __has_include(<CoreAudio/CATapDescription.h>)
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#define HAS_PROCESS_TAP 1
#endif

#include <dlfcn.h>
#include <libproc.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <set>

#include "audiocapture.h"
#include "log.h"

#ifdef HAS_PROCESS_TAP

// Seconds of sound the ring buffer holds while the writer thread is delayed
static const int s_RingSeconds = 8;

static const AudioObjectPropertyAddress s_ProcessListAddress =
{
  kAudioHardwarePropertyProcessObjectList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
};

static const AudioObjectPropertyAddress s_DefaultOutputAddress =
{
  kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
};

static const AudioObjectPropertyAddress s_TapFormatAddress =
{
  kAudioTapPropertyFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
};

static std::string ToLower(const std::string& p_Str)
{
  std::string str = p_Str;
  std::transform(str.begin(), str.end(), str.begin(),
                 [](unsigned char p_Char) { return static_cast<char>(tolower(p_Char)); });
  return str;
}

static std::string StatusString(const std::string& p_What, OSStatus p_Status)
{
  return p_What + " failed (" + std::to_string(static_cast<int>(p_Status)) + ")";
}

// --- Processes known to the audio system -----------------------------------

struct AudioProcess
{
  AudioObjectID m_ObjectId;
  pid_t m_Pid;
  bool m_IsPlaying;
  bool m_IsApp;                     // lives in an application bundle
  std::string m_AppName;            // name to show for it
  std::vector<std::string> m_Names; // names it can be selected by
};

static pid_t GetResponsiblePid(pid_t p_Pid)
{
  // the application a helper process belongs to, for example a browser for
  // its audio process; not in the SDK headers, so looked up at run time
  typedef pid_t (*ResponsiblePidFn)(pid_t);
  static const ResponsiblePidFn fn =
    reinterpret_cast<ResponsiblePidFn>(dlsym(RTLD_DEFAULT, "responsibility_get_pid_responsible_for_pid"));
  const pid_t pid = (fn != NULL) ? fn(p_Pid) : -1;
  return (pid > 0) ? pid : p_Pid;
}

// Adds the process name and the names of the application bundles it lives in,
// returns the outermost bundle name, or else the process name.
static std::string AddPidNames(pid_t p_Pid, std::vector<std::string>& p_Names, bool& p_IsApp)
{
  std::string appName;
  char path[PROC_PIDPATHINFO_MAXSIZE];
  const int pathLen = proc_pidpath(p_Pid, path, sizeof(path));
  NSString* pathStr = (pathLen > 0)
    ? [[NSFileManager defaultManager] stringWithFileSystemRepresentation:path length:static_cast<NSUInteger>(pathLen)]
    : nil;
  NSArray<NSString*>* components = pathStr.pathComponents;
  if (components.count > 0)
  {
    for (NSString* component in components)
    {
      if ([component.pathExtension isEqualToString:@"app"])
      {
        const std::string name = component.stringByDeletingPathExtension.UTF8String;
        p_Names.push_back(name);
        p_IsApp = true;
        if (appName.empty())
        {
          appName = name;
        }
      }
    }

    const std::string exeName = components.lastObject.UTF8String;
    p_Names.push_back(exeName);
    if (appName.empty())
    {
      appName = exeName;
    }
  }
  else
  {
    char name[2 * MAXCOMLEN + 1];
    if (proc_name(p_Pid, name, sizeof(name)) > 0)
    {
      p_Names.push_back(name);
      appName = name;
    }
  }

  return appName;
}

static std::vector<AudioProcess> GetAudioProcesses()
{
  std::vector<AudioProcess> processes;
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &s_ProcessListAddress, 0, NULL, &size) != noErr)
  {
    return processes;
  }

  std::vector<AudioObjectID> objectIds(size / sizeof(AudioObjectID));
  if (objectIds.empty() ||
      (AudioObjectGetPropertyData(kAudioObjectSystemObject, &s_ProcessListAddress, 0, NULL, &size,
                                  objectIds.data()) != noErr))
  {
    return processes;
  }

  objectIds.resize(size / sizeof(AudioObjectID));
  for (AudioObjectID objectId : objectIds)
  {
    AudioProcess process;
    process.m_ObjectId = objectId;
    process.m_Pid = -1;
    process.m_IsPlaying = false;
    process.m_IsApp = false;

    AudioObjectPropertyAddress address =
    {
      kAudioProcessPropertyPID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    size = sizeof(process.m_Pid);
    if ((AudioObjectGetPropertyData(objectId, &address, 0, NULL, &size, &process.m_Pid) != noErr) ||
        (process.m_Pid <= 0) || (process.m_Pid == getpid()))
    {
      continue;
    }

    UInt32 isPlaying = 0;
    address.mSelector = kAudioProcessPropertyIsRunningOutput;
    size = sizeof(isPlaying);
    if (AudioObjectGetPropertyData(objectId, &address, 0, NULL, &size, &isPlaying) == noErr)
    {
      process.m_IsPlaying = (isPlaying != 0);
    }

    CFStringRef bundleId = NULL;
    address.mSelector = kAudioProcessPropertyBundleID;
    size = sizeof(bundleId);
    if ((AudioObjectGetPropertyData(objectId, &address, 0, NULL, &size, &bundleId) == noErr) && (bundleId != NULL))
    {
      NSString* str = (__bridge_transfer NSString*)bundleId;
      if (str.length > 0)
      {
        process.m_Names.push_back(str.UTF8String);
      }
    }

    const std::string ownName = AddPidNames(process.m_Pid, process.m_Names, process.m_IsApp);
    const pid_t responsiblePid = GetResponsiblePid(process.m_Pid);
    const std::string responsibleName =
      (responsiblePid != process.m_Pid) ? AddPidNames(responsiblePid, process.m_Names, process.m_IsApp) : "";
    process.m_AppName = !responsibleName.empty() ? responsibleName : ownName;
    if (process.m_AppName.empty()) continue;

    processes.push_back(process);
  }

  return processes;
}

static std::vector<AudioObjectID> FindProcesses(const std::vector<AudioProcess>& p_Processes,
                                                const std::string& p_App)
{
  const std::string app = ToLower(p_App);
  std::vector<AudioObjectID> objectIds;
  for (const AudioProcess& process : p_Processes)
  {
    for (const std::string& name : process.m_Names)
    {
      if (ToLower(name).find(app) != std::string::npos)
      {
        objectIds.push_back(process.m_ObjectId);
        break;
      }
    }
  }

  std::sort(objectIds.begin(), objectIds.end());
  return objectIds;
}

// Lists what is playing and the applications that could be, leaving out the
// many system services that are known to the audio system but silent.
static std::string ListApps(const std::vector<AudioProcess>& p_Processes)
{
  std::set<std::string> playing;
  std::set<std::string> others;
  for (const AudioProcess& process : p_Processes)
  {
    if (process.m_IsPlaying)
    {
      playing.insert(process.m_AppName);
    }
    else if (process.m_IsApp)
    {
      others.insert(process.m_AppName);
    }
  }

  std::string list;
  for (const std::string& name : playing)
  {
    list += "\n  " + name + " (playing)";
  }

  for (const std::string& name : others)
  {
    if (playing.count(name) == 0)
    {
      list += "\n  " + name;
    }
  }

  return list.empty() ? " none" : list;
}

// Name, id and sample rate of the default output device, for the log.
static std::string DescribeDefaultOutput()
{
  AudioObjectID deviceId = kAudioObjectUnknown;
  UInt32 size = sizeof(deviceId);
  if ((AudioObjectGetPropertyData(kAudioObjectSystemObject, &s_DefaultOutputAddress, 0, NULL, &size,
                                  &deviceId) != noErr) || (deviceId == kAudioObjectUnknown))
  {
    return "unknown";
  }

  std::string name = "unnamed";
  CFStringRef nameRef = NULL;
  AudioObjectPropertyAddress address =
  {
    kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
  };
  size = sizeof(nameRef);
  if ((AudioObjectGetPropertyData(deviceId, &address, 0, NULL, &size, &nameRef) == noErr) && (nameRef != NULL))
  {
    NSString* str = (__bridge_transfer NSString*)nameRef;
    if (str.UTF8String != NULL)
    {
      name = str.UTF8String;
    }
  }

  Float64 sampleRate = 0.0;
  address.mSelector = kAudioDevicePropertyNominalSampleRate;
  size = sizeof(sampleRate);
  AudioObjectGetPropertyData(deviceId, &address, 0, NULL, &size, &sampleRate);
  return "\"" + name + "\" (id " + std::to_string(deviceId) + ", " +
    std::to_string(static_cast<int>(sampleRate + 0.5)) + " Hz)";
}

static NSArray<NSNumber*>* ToNumbers(const std::vector<AudioObjectID>& p_ObjectIds)
{
  NSMutableArray<NSNumber*>* numbers = [NSMutableArray array];
  for (AudioObjectID objectId : p_ObjectIds)
  {
    [numbers addObject:@(objectId)];
  }

  return numbers;
}

// --- Capture ---------------------------------------------------------------

class API_AVAILABLE(macos(14.2)) AudioCaptureMac : public AudioCapture
{
public:
  AudioCaptureMac()
    : m_TapId(kAudioObjectUnknown)
    , m_DeviceId(kAudioObjectUnknown)
    , m_ProcId(NULL)
    , m_TapDescription(nil)
    , m_IsRunning(false)
    , m_SampleRate(0)
    , m_Channels(0)
    , m_Dropped(0)
    , m_NeedsRestart(false)
  {
  }

  virtual ~AudioCaptureMac()
  {
    Stop();
  }

  virtual bool Start(const std::string& p_App, std::string& p_Error)
  {
    Stop();

    std::lock_guard<std::mutex> lock(m_Mutex);
    @autoreleasepool
    {
      m_App = p_App;
      m_NeedsRestart = false;
      if (!m_App.empty())
      {
        const std::vector<AudioProcess> processes = GetAudioProcesses();
        m_Processes = FindProcesses(processes, m_App);
        if (m_Processes.empty())
        {
          p_Error = "no application with sound matches \"" + m_App + "\", available:" + ListApps(processes);
          return false;
        }

        m_TapDescription = [[CATapDescription alloc] initStereoMixdownOfProcesses:ToNumbers(m_Processes)];
      }
      else
      {
        m_Processes.clear();
        m_TapDescription = [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:@[]];
      }

      m_TapDescription.name = @"namp";
      m_TapDescription.UUID = [NSUUID UUID];
      m_TapDescription.privateTap = YES;
      m_TapDescription.muteBehavior = CATapUnmuted;

      OSStatus status = AudioHardwareCreateProcessTap(m_TapDescription, &m_TapId);
      if (status != noErr)
      {
        m_TapId = kAudioObjectUnknown;
        p_Error = StatusString("creating audio tap", status);
        return false;
      }

      AudioStreamBasicDescription format = {};
      UInt32 size = sizeof(format);
      status = AudioObjectGetPropertyData(m_TapId, &s_TapFormatAddress, 0, NULL, &size, &format);
      const UInt32 floatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
      if ((status != noErr) || (format.mFormatID != kAudioFormatLinearPCM) ||
          ((format.mFormatFlags & floatFlags) != floatFlags) || (format.mBitsPerChannel != 32) ||
          (format.mChannelsPerFrame < 1) || (format.mSampleRate < 1.0))
      {
        p_Error = (status != noErr) ? StatusString("reading audio tap format", status)
                                    : "audio tap has an unsupported sample format";
        Destroy();
        return false;
      }

      m_SampleRate = static_cast<int>(format.mSampleRate + 0.5);
      m_Channels = static_cast<int>(format.mChannelsPerFrame);

      NSDictionary* deviceDescription = @{
        @kAudioAggregateDeviceNameKey: @"namp",
        @kAudioAggregateDeviceUIDKey: [[NSUUID UUID] UUIDString],
        @kAudioAggregateDeviceIsPrivateKey: @YES,
        @kAudioAggregateDeviceIsStackedKey: @NO,
        @kAudioAggregateDeviceTapAutoStartKey: @YES,
        @kAudioAggregateDeviceTapListKey: @[
          @{
            @kAudioSubTapUIDKey: m_TapDescription.UUID.UUIDString,
            @kAudioSubTapDriftCompensationKey: @YES,
          },
        ],
      };
      status = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)deviceDescription, &m_DeviceId);
      if (status != noErr)
      {
        m_DeviceId = kAudioObjectUnknown;
        p_Error = StatusString("creating audio capture device", status);
        Destroy();
        return false;
      }

      if (m_Ring)
      {
        m_Dropped += m_Ring->GetDropped();
      }

      m_Ring.reset(new SampleRing(static_cast<size_t>(m_SampleRate) * static_cast<size_t>(m_Channels) *
                                  s_RingSeconds));

      status = AudioDeviceCreateIOProcID(m_DeviceId, IOProc, this, &m_ProcId);
      if (status != noErr)
      {
        m_ProcId = NULL;
        p_Error = StatusString("creating audio callback", status);
        Destroy();
        return false;
      }

      status = AudioDeviceStart(m_DeviceId, m_ProcId);
      if (status != noErr)
      {
        p_Error = StatusString("starting audio capture", status);
        Destroy();
        return false;
      }

      m_IsRunning = true;
      Log::Info("capture started, tap of %s, %d Hz, %d channels, output device %s",
                m_App.empty() ? "all output" : (std::to_string(m_Processes.size()) + " processes").c_str(),
                m_SampleRate, m_Channels, DescribeDefaultOutput().c_str());
    }

    AudioObjectAddPropertyListener(kAudioObjectSystemObject, &s_DefaultOutputAddress, RestartListener, this);
    AudioObjectAddPropertyListener(m_TapId, &s_TapFormatAddress, RestartListener, this);
    if (!m_App.empty())
    {
      AudioObjectAddPropertyListener(kAudioObjectSystemObject, &s_ProcessListAddress, ProcessListListener, this);
    }

    return true;
  }

  virtual void Stop()
  {
    AudioObjectID tapId = kAudioObjectUnknown;
    bool hasProcessListener = false;
    {
      std::lock_guard<std::mutex> lock(m_Mutex);
      if (!m_IsRunning) return;

      m_IsRunning = false;
      tapId = m_TapId;
      hasProcessListener = !m_App.empty();
    }

    // not under the lock, a listener may be waiting for it right now
    AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &s_DefaultOutputAddress, RestartListener, this);
    AudioObjectRemovePropertyListener(tapId, &s_TapFormatAddress, RestartListener, this);
    if (hasProcessListener)
    {
      AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &s_ProcessListAddress, ProcessListListener, this);
    }

    std::lock_guard<std::mutex> lock(m_Mutex);
    Destroy();
    Log::Info("capture stopped");
  }

  virtual int GetSampleRate() const
  {
    return m_SampleRate;
  }

  virtual int GetChannels() const
  {
    return m_Channels;
  }

  virtual size_t Read(float* p_Samples, size_t p_MaxCount)
  {
    return m_Ring ? m_Ring->Read(p_Samples, p_MaxCount) : 0;
  }

  virtual size_t GetDropped() const
  {
    return m_Dropped + (m_Ring ? m_Ring->GetDropped() : 0);
  }

  virtual bool NeedsRestart() const
  {
    return m_NeedsRestart;
  }

  virtual std::string GetSilenceHint() const
  {
    return "no sound received: if something is playing, allow the terminal application in\n"
           "System Settings > Privacy & Security > Screen & System Audio Recording, under\n"
           "System Audio Recording Only";
  }

private:
  // caller holds the lock
  void Destroy()
  {
    if (m_DeviceId != kAudioObjectUnknown)
    {
      if (m_ProcId != NULL)
      {
        AudioDeviceStop(m_DeviceId, m_ProcId);
        AudioDeviceDestroyIOProcID(m_DeviceId, m_ProcId);
        m_ProcId = NULL;
      }

      AudioHardwareDestroyAggregateDevice(m_DeviceId);
      m_DeviceId = kAudioObjectUnknown;
    }

    if (m_TapId != kAudioObjectUnknown)
    {
      AudioHardwareDestroyProcessTap(m_TapId);
      m_TapId = kAudioObjectUnknown;
    }

    m_TapDescription = nil;
  }

  // Follows the application when its set of audio processes changes, for
  // example when a player starts a new process for the next track.
  void UpdateProcesses()
  {
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!m_IsRunning || m_App.empty()) return;

    @autoreleasepool
    {
      const std::vector<AudioObjectID> processes = FindProcesses(GetAudioProcesses(), m_App);
      if (processes.empty() || (processes == m_Processes)) return;

      Log::Info("application now has %d audio processes, was %d", static_cast<int>(processes.size()),
                static_cast<int>(m_Processes.size()));
      m_Processes = processes;
      m_TapDescription.processes = ToNumbers(m_Processes);
      const AudioObjectPropertyAddress address =
      {
        kAudioTapPropertyDescription, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
      };
      CFTypeRef description = (__bridge CFTypeRef)m_TapDescription;
      if (AudioObjectSetPropertyData(m_TapId, &address, 0, NULL, sizeof(description), &description) != noErr)
      {
        // a new tap picks them up instead
        Log::Warning("updating the tap failed, restart needed");
        m_NeedsRestart = true;
      }
    }
  }

  static OSStatus IOProc(AudioObjectID, const AudioTimeStamp*, const AudioBufferList* p_InputData,
                         const AudioTimeStamp*, AudioBufferList*, const AudioTimeStamp*, void* p_ClientData)
  {
    AudioCaptureMac* self = static_cast<AudioCaptureMac*>(p_ClientData);
    if ((p_InputData == NULL) || (p_InputData->mNumberBuffers == 0)) return noErr;

    const UInt32 channels = static_cast<UInt32>(self->m_Channels);
    const AudioBuffer& first = p_InputData->mBuffers[0];
    if ((p_InputData->mNumberBuffers == 1) && (first.mNumberChannels == channels))
    {
      // interleaved
      if (first.mData != NULL)
      {
        self->m_Ring->Write(static_cast<const float*>(first.mData), first.mDataByteSize / sizeof(float));
      }
    }
    else if (p_InputData->mNumberBuffers == channels)
    {
      // one buffer per channel
      static const size_t maxFrames = 256;
      float samples[maxFrames * 8];
      if (channels > 8) return noErr;

      size_t frames = first.mDataByteSize / sizeof(float);
      size_t offset = 0;
      while (frames > 0)
      {
        const size_t count = std::min(frames, maxFrames);
        for (UInt32 channel = 0; channel < channels; ++channel)
        {
          const float* data = static_cast<const float*>(p_InputData->mBuffers[channel].mData);
          for (size_t i = 0; i < count; ++i)
          {
            samples[(i * channels) + channel] = (data != NULL) ? data[offset + i] : 0.0f;
          }
        }

        self->m_Ring->Write(samples, count * channels);
        offset += count;
        frames -= count;
      }
    }

    return noErr;
  }

  static OSStatus RestartListener(AudioObjectID, UInt32 p_NumAddresses, const AudioObjectPropertyAddress* p_Addresses,
                                  void* p_ClientData)
  {
    const bool isOutputChange =
      (p_NumAddresses > 0) && (p_Addresses[0].mSelector == kAudioHardwarePropertyDefaultOutputDevice);
    Log::Info("%s, now %s, restart needed", isOutputChange ? "default output device changed" : "tap format changed",
              DescribeDefaultOutput().c_str());
    static_cast<AudioCaptureMac*>(p_ClientData)->m_NeedsRestart = true;
    return noErr;
  }

  static OSStatus ProcessListListener(AudioObjectID, UInt32, const AudioObjectPropertyAddress*,
                                      void* p_ClientData)
  {
    static_cast<AudioCaptureMac*>(p_ClientData)->UpdateProcesses();
    return noErr;
  }

private:
  std::mutex m_Mutex;
  AudioObjectID m_TapId;
  AudioObjectID m_DeviceId;
  AudioDeviceIOProcID m_ProcId;
  CATapDescription* m_TapDescription;
  std::string m_App;
  std::vector<AudioObjectID> m_Processes;
  bool m_IsRunning;
  int m_SampleRate;
  int m_Channels;
  std::unique_ptr<SampleRing> m_Ring;
  size_t m_Dropped;
  std::atomic<bool> m_NeedsRestart;
};

#endif // HAS_PROCESS_TAP

// Reports that this system cannot capture audio output.
class AudioCaptureUnavailable : public AudioCapture
{
public:
  virtual bool Start(const std::string&, std::string& p_Error)
  {
    p_Error = "recording requires macOS 14.2 or later";
    return false;
  }

  virtual void Stop() {}
  virtual int GetSampleRate() const { return 0; }
  virtual int GetChannels() const { return 0; }
  virtual size_t Read(float*, size_t) { return 0; }
  virtual size_t GetDropped() const { return 0; }
  virtual bool NeedsRestart() const { return false; }
  virtual std::string GetSilenceHint() const { return ""; }
};

AudioCapture* AudioCapture::Create()
{
#ifdef HAS_PROCESS_TAP
  if (@available(macOS 14.2, *))
  {
    return new AudioCaptureMac();
  }
#endif

  return new AudioCaptureUnavailable();
}
