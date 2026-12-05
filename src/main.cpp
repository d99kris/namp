// main.cpp
//
// Copyright (C) 2017-2026 Kristofer Berggren
// All rights reserved.
//
// namp is distributed under the GPLv2 license, see LICENSE for details.
//

#include <cstring>
#include <iostream>

#include <fcntl.h>
#include <unistd.h>

#ifdef HAS_GUI
#include <QApplication>
#include <QFile>
#include <QIcon>
#include <QPixmap>
#endif
#include <QAudioDecoder>
#include <QCoreApplication>
#include <QSettings>
#include <QSocketNotifier>
#include <QTimer>

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QMediaFormat>
#endif

#include "audioplayer.h"
#ifdef HAS_GUI
#include "cdgwindow.h"
#include "lyricscache.h"
#include "lyricsprovider.h"
#include "lyricswindow.h"
#ifdef __APPLE__
#include "macdock.h"
#endif
#endif
#include "log.h"
#ifdef HAS_RECORDING
#include "recorder.h"
#endif
#ifdef HAS_BUNDLED_THEMES
#include "theme.h"
#endif
#include "uikeyhandler.h"
#include "uiview.h"
#include "version.h"

static void ShowHelp();
static void ShowVersion();
static void InitStdErrRedirect(const std::string& p_Path);
static void CleanupStdErrRedirect();

static int s_OrgStdErr = -1;
static int s_NewStdErr = -1;

int main(int argc, char *argv[])
{
  // Recording uses neither the player nor its user interface
  if ((argc > 1) && ((strcmp(argv[1], "-r") == 0) || (strcmp(argv[1], "--record") == 0)))
  {
#ifdef HAS_RECORDING
    return Recorder::Main(argc, argv);
#else
    std::cerr << "this namp was built without recording support, please see:\n";
    std::cerr << "https://github.com/d99kris/namp/blob/master/doc/RECORDING.md\n";
    return 1;
#endif
  }

  Log::SetPath("/tmp/namp.log");
  Log::SetDebugEnabled(false);

#ifdef HAS_GUI
  QApplication application(argc, argv);
  {
    QFile iconFile(":/namp.png");
    if (iconFile.open(QIODevice::ReadOnly))
    {
      QByteArray iconData = iconFile.readAll();
      iconFile.close();
      QPixmap iconPixmap;
      iconPixmap.loadFromData(iconData);
      QApplication::setWindowIcon(QIcon(iconPixmap));
#ifdef __APPLE__
      SetDockIcon(iconData.constData(), static_cast<size_t>(iconData.size()));
#endif
    }
  }
  qRegisterMetaType<LyricsData>("LyricsData");
#else
  QCoreApplication application(argc, argv);
#endif

  Log::Info("namp v" VERSION);

  // Handle arguments
  QStringList arguments = QCoreApplication::arguments();
  arguments.removeAt(0);
  bool setup = false;
  bool clearCache = false;
#ifdef HAS_BUNDLED_THEMES
  bool themeInstall = false;
  std::string theme;
#endif
  if (arguments.size() == 0)
  {
    ShowHelp();
    return 1;
  }
  else if ((arguments.size() > 0) && ((arguments.at(0) == "-h") || (arguments.at(0) == "--help")))
  {
    ShowHelp();
    return 0;
  }
  else if ((arguments.size() > 0) && ((arguments.at(0) == "-v") || (arguments.at(0) == "--version")))
  {
    ShowVersion();
    return 0;
  }
  else if ((arguments.size() > 0) && ((arguments.at(0) == "-s") || (arguments.at(0) == "--setup")))
  {
    setup = true;
  }
#ifdef HAS_GUI
  else if ((arguments.size() > 0) && ((arguments.at(0) == "-c") || (arguments.at(0) == "--clear")))
  {
    clearCache = true;
  }
#endif
#ifdef HAS_BUNDLED_THEMES
  else if ((arguments.size() > 0) && ((arguments.at(0) == "-t") || (arguments.at(0) == "--theme")))
  {
    // optional theme name, prompt for selection if not specified
    themeInstall = true;
    if ((arguments.size() > 1) && !arguments.at(1).startsWith("-"))
    {
      theme = arguments.at(1).toStdString();
    }
  }
#endif

  // Init application identity (determines config paths)
  QCoreApplication::setApplicationName("namp");
  QCoreApplication::setOrganizationName("nope");
  QCoreApplication::setOrganizationDomain("nope.se");

#ifdef HAS_BUNDLED_THEMES
  if (themeInstall)
  {
    return Theme::Install(theme) ? 0 : 1;
  }
#endif

  // Init environment
  InitStdErrRedirect("/dev/null");
  srand(time(0));

  // Init settings
  QSettings settings;

#ifdef HAS_GUI
  if (clearCache)
  {
    const QString cacheDir = LyricsCache::GetDir();
    if (!LyricsCache::Clear())
    {
      std::cerr << "failed to clear lyrics cache " << cacheDir.toStdString() << "\n";
      return 1;
    }

    std::cout << "cleared lyrics cache " << cacheDir.toStdString() << "\n";
    return 0;
  }
#endif

  Scrobbler* scrobbler = NULL;

  if (setup)
  {
    std::cout << "last.fm scrobbler account setup\n";
    std::cout << "user: ";
    std::string user;
    std::getline(std::cin, user);
    std::cout << "pass: ";
    std::string pass;
    pass = Scrobbler::GetPass();
    if (!pass.empty())
    {
      pass = Scrobbler::MD5(pass);
    }

    scrobbler = new Scrobbler(&application, user, pass);

    settings.setValue("scrobbler/user", QString::fromStdString(user));
    settings.setValue("scrobbler/pass", QString::fromStdString(pass));

    return 0;
  }

  // Check dependencies
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
  const bool isMp3DecodeSupported = QMediaFormat().supportedAudioCodecs(QMediaFormat::Decode).contains(QMediaFormat::AudioCodec::MP3);
#else
  const bool isMp3DecodeSupported = QAudioDecoder::hasSupport("audio/mpeg");
#endif
  if (!isMp3DecodeSupported)
  {
    std::cout << "warning: mp3 decode support not detected, please see:\n";
    std::cout << "https://github.com/d99kris/namp/blob/master/doc/CODECS.md\n";
  }

  // Init player
  AudioPlayer audioPlayer(&application);
  if (!audioPlayer.IsInited())
  {
    std::cout << "failed to init audio output\n";
    return 1;
  }

  // Init scrobbler
  std::string user = settings.value("scrobbler/user", "").toString().toStdString();
  std::string pass = settings.value("scrobbler/pass", "").toString().toStdString();
  if (!user.empty() && !pass.empty())
  {
    scrobbler = new Scrobbler(&application, user, pass);
  }
  else
  {
    Log::Debug("Scrobbler disabled");
  }

  // Init ui
  UIView uiView(&application, scrobbler);
  UIKeyhandler uiKeyhandler(&application);

  // Signals to application
  QObject::connect(&uiKeyhandler, SIGNAL(Quit()), &application, SLOT(quit()));

  // Signals to audio player
  QObject::connect(&uiKeyhandler, SIGNAL(Previous()), &audioPlayer, SLOT(Previous()));
  QObject::connect(&uiKeyhandler, SIGNAL(Play()), &audioPlayer, SLOT(Play()));
  QObject::connect(&uiKeyhandler, SIGNAL(Pause()), &audioPlayer, SLOT(Pause()));
  QObject::connect(&uiKeyhandler, SIGNAL(Stop()), &audioPlayer, SLOT(Stop()));
  QObject::connect(&uiKeyhandler, SIGNAL(Next()), &audioPlayer, SLOT(Next()));
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleShuffle()), &audioPlayer, SLOT(ToggleShuffle()));
  QObject::connect(&uiKeyhandler, SIGNAL(VolumeUp()), &audioPlayer, SLOT(VolumeUp()));
  QObject::connect(&uiKeyhandler, SIGNAL(VolumeDown()), &audioPlayer, SLOT(VolumeDown()));
  QObject::connect(&uiKeyhandler, SIGNAL(SkipBackward()), &audioPlayer, SLOT(SkipBackward()));
  QObject::connect(&uiKeyhandler, SIGNAL(SkipForward()), &audioPlayer, SLOT(SkipForward()));
  QObject::connect(&uiKeyhandler, SIGNAL(SetVolume(int)), &audioPlayer, SLOT(SetVolume(int)));
  QObject::connect(&uiKeyhandler, SIGNAL(SetPosition(int)), &audioPlayer, SLOT(SetPosition(int)));
  QObject::connect(&uiKeyhandler, SIGNAL(ExternalEdit()), &uiView, SLOT(ExternalEdit()));
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleAnalyzer()), &uiView, SLOT(ToggleAnalyzer()));
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleFolders()), &uiView, SLOT(ToggleFolders()));
  QObject::connect(&uiKeyhandler, SIGNAL(Enqueue()), &uiView, SLOT(Enqueue()));
  QObject::connect(&uiKeyhandler, SIGNAL(Unenqueue()), &uiView, SLOT(Unenqueue()));
  QObject::connect(&uiView, SIGNAL(ExternalEdit(int)), &audioPlayer, SLOT(ExternalEdit(int)));
  QObject::connect(&uiView, SIGNAL(SetCurrentIndex(int)), &audioPlayer, SLOT(SetCurrentIndex(int)));
  QObject::connect(&uiView, SIGNAL(Play()), &audioPlayer, SLOT(Play()));
  QObject::connect(&uiView, SIGNAL(AnalyzerEnabled(bool)), &audioPlayer, SLOT(SetAnalyzerEnabled(bool)));
  QObject::connect(&uiView, SIGNAL(EnqueueTrack(int)), &audioPlayer, SLOT(EnqueueTrack(int)));
  QObject::connect(&uiView, SIGNAL(UnenqueueTrack(int)), &audioPlayer, SLOT(UnenqueueTrack(int)));

  // Signals to ui view
  QObject::connect(&audioPlayer, SIGNAL(PlaylistUpdated(const QVector<QString>&)), &uiView, SLOT(PlaylistUpdated(const QVector<QString>&)));
  QObject::connect(&audioPlayer, SIGNAL(PositionChanged(qint64)), &uiView, SLOT(PositionChanged(qint64)));
  QObject::connect(&audioPlayer, SIGNAL(DurationChanged(qint64)), &uiView, SLOT(DurationChanged(qint64)));
  QObject::connect(&audioPlayer, SIGNAL(CurrentIndexChanged(int)), &uiView, SLOT(CurrentIndexChanged(int)));
  QObject::connect(&audioPlayer, SIGNAL(VolumeChanged(int)), &uiView, SLOT(VolumeChanged(int)));
  QObject::connect(&audioPlayer, SIGNAL(PlaybackModeUpdated(bool)), &uiView, SLOT(PlaybackModeUpdated(bool)));
  QObject::connect(&audioPlayer, SIGNAL(RefreshTrackData(int)), &uiView, SLOT(RefreshTrackData(int)));
  QObject::connect(&audioPlayer, SIGNAL(SpectrumChanged(const QVector<float>&)), &uiView, SLOT(SpectrumChanged(const QVector<float>&)));
  QObject::connect(&audioPlayer, SIGNAL(QueueUpdated(const QVector<int>&)), &uiView, SLOT(QueueUpdated(const QVector<int>&)));
  QObject::connect(&uiKeyhandler, SIGNAL(Search()), &uiView, SLOT(Search()));
  QObject::connect(&uiKeyhandler, SIGNAL(SelectPrevious()), &uiView, SLOT(SelectPrevious()));
  QObject::connect(&uiKeyhandler, SIGNAL(SelectNext()), &uiView, SLOT(SelectNext()));
  QObject::connect(&uiKeyhandler, SIGNAL(PagePrevious()), &uiView, SLOT(PagePrevious()));
  QObject::connect(&uiKeyhandler, SIGNAL(PageNext()), &uiView, SLOT(PageNext()));
  QObject::connect(&uiKeyhandler, SIGNAL(Home()), &uiView, SLOT(Home()));
  QObject::connect(&uiKeyhandler, SIGNAL(End()), &uiView, SLOT(End()));
  QObject::connect(&uiKeyhandler, SIGNAL(PlaySelected()), &uiView, SLOT(PlaySelected()));
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleWindow()), &uiView, SLOT(ToggleWindow()));
  QObject::connect(&uiKeyhandler, SIGNAL(KeyPress(int)), &uiView, SLOT(KeyPress(int)));
  QObject::connect(&uiKeyhandler, SIGNAL(MouseEventRequest(int, int, uint32_t)), &uiView, SLOT(MouseEventRequest(int, int, uint32_t)));

  // Signals to ui key handler
  QSocketNotifier socketNotifier(fileno(stdin), QSocketNotifier::Read, &application);
  QObject::connect(&socketNotifier, SIGNAL(activated(int)), &uiKeyhandler, SLOT(ProcessKeyEvent()));
  QObject::connect(&uiView, SIGNAL(UIStateUpdated(UIState)), &uiKeyhandler, SLOT(UIStateUpdated(UIState)));
  QObject::connect(&uiView, SIGNAL(ProcessMouseEvent(const UIMouseEvent&)), &uiKeyhandler, SLOT(ProcessMouseEvent(const UIMouseEvent&)));

#ifdef HAS_GUI
  // Init CDG window
  CdgWindow cdgWindow;
  QObject::connect(&audioPlayer, SIGNAL(TrackChanged(const QString&)), &cdgWindow, SLOT(TrackChanged(const QString&)));
  QObject::connect(&audioPlayer, SIGNAL(PositionChanged(qint64)), &cdgWindow, SLOT(PositionChanged(qint64)));
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleCdg()), &cdgWindow, SLOT(ToggleCdg()));
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleFullScreen()), &cdgWindow, SLOT(ToggleFullScreen()));
  QObject::connect(&cdgWindow, SIGNAL(KeyReceived()), &uiKeyhandler, SLOT(ProcessKeyEvent()));
  QObject::connect(&cdgWindow, SIGNAL(CdgUpdated(bool, bool)), &uiView, SLOT(CdgUpdated(bool, bool)));

  // Init lyrics
  LyricsProvider lyricsProvider(&application);
  LyricsWindow lyricsWindow;
  QObject::connect(&audioPlayer, SIGNAL(TrackChanged(const QString&)), &lyricsProvider, SLOT(TrackChanged(const QString&)));
  QObject::connect(&audioPlayer, SIGNAL(RefreshLyrics(const QString&)), &lyricsProvider, SLOT(TrackChanged(const QString&)));
  QObject::connect(&uiKeyhandler, SIGNAL(RefetchLyrics()), &lyricsProvider, SLOT(RefetchLyrics()));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsReady(const LyricsData&)), &lyricsWindow, SLOT(SetLyrics(const LyricsData&)));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsCleared()), &lyricsWindow, SLOT(ClearLyrics()));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsLoading()), &lyricsWindow, SLOT(LyricsLoading()));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsServiceBusy()), &lyricsWindow, SLOT(ClearLyrics()));
  QObject::connect(&lyricsWindow, SIGNAL(EnabledChanged(bool)), &lyricsProvider, SLOT(SetEnabled(bool)));
  QObject::connect(&lyricsWindow, SIGNAL(EnabledChanged(bool)), &uiView, SLOT(LyricsUpdated(bool)));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsReady(const LyricsData&)), &uiView, SLOT(SetLyrics(const LyricsData&)));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsCleared()), &uiView, SLOT(ClearLyrics()));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsLoading()), &uiView, SLOT(LyricsLoading()));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsRetrying(int, int)), &uiView, SLOT(LyricsRetrying(int, int)));
  QObject::connect(&lyricsProvider, SIGNAL(LyricsServiceBusy()), &uiView, SLOT(LyricsServiceBusy()));
  uiView.SetLyricsAvailable(true);
  QObject::connect(&audioPlayer, SIGNAL(PositionChanged(qint64)), &lyricsWindow, SLOT(PositionChanged(qint64)));
  QObject::connect(&audioPlayer, SIGNAL(DurationChanged(qint64)), &lyricsWindow, SLOT(DurationChanged(qint64)));
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleLyrics()), &lyricsWindow, SLOT(ToggleLyrics()));
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleFullScreen()), &lyricsWindow, SLOT(ToggleFullScreen()));
  QObject::connect(&uiKeyhandler, SIGNAL(LyricsZoomIn()), &lyricsWindow, SLOT(ZoomIn()));
  QObject::connect(&uiKeyhandler, SIGNAL(LyricsZoomOut()), &lyricsWindow, SLOT(ZoomOut()));
  QObject::connect(&uiKeyhandler, SIGNAL(LyricsZoomReset()), &lyricsWindow, SLOT(ZoomReset()));
  QObject::connect(&lyricsWindow, SIGNAL(KeyReceived()), &uiKeyhandler, SLOT(ProcessKeyEvent()));

  // Lyrics window enable / disable (terminal lyrics when disabled)
  QObject::connect(&uiKeyhandler, SIGNAL(ToggleLyricsWindow()), &uiView, SLOT(ToggleLyricsWindow()));
  QObject::connect(&uiView, SIGNAL(LyricsWindowEnabledChanged(bool)), &lyricsWindow, SLOT(SetWindowEnabled(bool)));
#endif

  // Apply settings
  bool shuffle = settings.value("player/shuffle", false).toBool();
  emit audioPlayer.SetPlaybackMode(shuffle);
  int volume = settings.value("player/volume", 100).toInt();
  emit audioPlayer.SetVolume(volume);
  QString currentTrack = settings.value("player/track", "").toString();
  bool scrollTitle = settings.value("ui/scrolltitle", false).toBool();
  uiView.SetScrollTitle(scrollTitle);
  bool viewPosition = settings.value("ui/viewposition", true).toBool();
  uiView.SetViewPosition(viewPosition);
  bool viewAnalyzer = settings.value("ui/viewanalyzer", true).toBool();
  uiView.SetViewAnalyzer(viewAnalyzer);
  bool viewFolders = settings.value("ui/viewfolders", false).toBool();
  uiView.SetViewFolders(viewFolders);
#ifdef HAS_GUI
  bool viewLyricsWindow = settings.value("ui/viewlyricswindow", false).toBool();
  uiView.SetLyricsWindowEnabled(viewLyricsWindow);
  bool viewCdg = settings.value("ui/viewcdg", true).toBool();
  cdgWindow.SetEnabled(viewCdg);
  bool viewLyrics = settings.value("ui/viewlyrics", false).toBool();
  lyricsWindow.SetEnabled(viewLyrics);
  lyricsProvider.SetEnabled(viewLyrics);
  float lyricsZoom = settings.value("ui/lyricszoom", static_cast<double>(lyricsWindow.GetDefaultFontScale())).toFloat();
  lyricsWindow.SetFontScale(lyricsZoom);
  QByteArray cdgGeometry = settings.value("ui/cdggeometry").toByteArray();
  if (!cdgGeometry.isEmpty())
    cdgWindow.restoreGeometry(cdgGeometry);
  QByteArray lyricsGeometry = settings.value("ui/lyricsgeometry").toByteArray();
  if (!lyricsGeometry.isEmpty())
    lyricsWindow.restoreGeometry(lyricsGeometry);
#endif

  // Set playlist and track
  audioPlayer.SetPlaylist(arguments, currentTrack);

  // Restore queue (if enabled and path arguments match the previous session)
  bool persistQueue = settings.value("player/persist_queue", true).toBool();
  if (persistQueue)
  {
    QStringList savedArguments = settings.value("player/arguments").toStringList();
    QStringList savedSorted = savedArguments;
    savedSorted.sort();
    QStringList currentSorted = arguments;
    currentSorted.sort();
    if (savedSorted == currentSorted)
    {
      QStringList savedQueue = settings.value("player/queue").toStringList();
      QVector<QString> queuePaths;
      for (const QString& path : savedQueue) queuePaths.append(path);
      audioPlayer.SetQueuePaths(queuePaths);
    }
  }

  // Start playback and main event loop
  audioPlayer.Play();
  int rv = application.exec();

  // Stop audio backend cleanly before settings save / teardown
  audioPlayer.Shutdown();
  QCoreApplication::processEvents();

  // Save settings
  audioPlayer.GetPlaybackMode(shuffle);
  settings.setValue("player/shuffle", shuffle);
  audioPlayer.GetVolume(volume);
  settings.setValue("player/volume", volume);
  audioPlayer.GetCurrentTrack(currentTrack);
  settings.setValue("player/track", currentTrack);
  settings.setValue("player/persist_queue", persistQueue);
  if (persistQueue)
  {
    QVector<QString> queuePaths;
    audioPlayer.GetQueuePaths(queuePaths);
    QStringList queueList;
    for (const QString& path : queuePaths) queueList.append(path);
    settings.setValue("player/arguments", arguments);
    settings.setValue("player/queue", queueList);
  }
  else
  {
    settings.remove("player/arguments");
    settings.remove("player/queue");
  }
  uiView.GetScrollTitle(scrollTitle);
  settings.setValue("ui/scrolltitle", scrollTitle);
  uiView.GetViewPosition(viewPosition);
  settings.setValue("ui/viewposition", viewPosition);
  uiView.GetViewAnalyzer(viewAnalyzer);
  settings.setValue("ui/viewanalyzer", viewAnalyzer);
  uiView.GetViewFolders(viewFolders);
  settings.setValue("ui/viewfolders", viewFolders);
#ifdef HAS_GUI
  uiView.GetLyricsWindowEnabled(viewLyricsWindow);
  settings.setValue("ui/viewlyricswindow", viewLyricsWindow);
  cdgWindow.GetEnabled(viewCdg);
  settings.setValue("ui/viewcdg", viewCdg);
  lyricsWindow.GetEnabled(viewLyrics);
  settings.setValue("ui/viewlyrics", viewLyrics);
  lyricsWindow.GetFontScale(lyricsZoom);
  settings.setValue("ui/lyricszoom", lyricsZoom);
  settings.setValue("ui/cdggeometry", cdgWindow.saveGeometry());
  settings.setValue("ui/lyricsgeometry", lyricsWindow.saveGeometry());
#endif

  // Cleanup
  if (scrobbler != NULL)
  {
    delete scrobbler;
    scrobbler = NULL;
  }

  // Cleanup environment
  CleanupStdErrRedirect();

  // Exit
  return rv;
}

static void ShowHelp()
{
  std::cout <<
    "namp is a minimalistic terminal-based audio player.\n"
    "\n"
    "Usage: namp OPTION\n"
    "   or: namp PATH...\n"
    "\n"
    "Command-line Options:\n"
#ifdef HAS_GUI
    "   -c, --clear       clear lyrics cache and exit\n"
#endif
    "   -h, --help        display this help and exit\n"
#ifdef HAS_RECORDING
    "   -r, --record [--auto [SECS]] [--app NAME]\n"
    "                     record the audio output of the computer to\n"
    "                     namp1.mp3 (or the lowest free number), with\n"
    "                     --auto one file per track split on silence,\n"
    "                     with --app only the named application (macOS)\n"
#endif
    "   -s, --setup       setup last.fm scrobbling account\n"
#ifdef HAS_BUNDLED_THEMES
    "   -t, --theme [THEME]\n"
    "                     install color theme, or select from list of\n"
    "                     available themes if not specified\n"
#endif
    "   -v, --version     output version information and exit\n"
    "   PATH              file or directory to add to playlist\n"
    "\n"
    "Command-line Examples:\n"
    "   namp ~/Music      play all files in ~/Music\n"
    "   namp hello.mp3    play hello.mp3\n"
#ifdef HAS_RECORDING
    "   namp -r           record what the computer is playing\n"
#endif
#ifdef HAS_BUNDLED_THEMES
    "   namp -t pastel-blue\n"
    "                     install the pastel-blue color theme\n"
#endif
    "\n"
    "Interactive Commands:\n"
    "   z                 previous track\n"
    "   x                 play\n"
    "   c                 pause\n"
    "   v                 stop\n"
    "   b                 next track\n"
    "   q,ESC             quit\n"
    "   /,j               find\n"
    "   up,+              volume up\n"
    "   down,-            volume down\n"
    "   left              skip/fast backward\n"
    "   right             skip/fast forward\n"
    "   home              playlist top\n"
    "   end               playlist end\n"
    "   pgup              playlist previous page\n"
    "   pgdn              playlist next page\n"
    "   ENTER             play selected track\n"
    "   TAB               toggle main window / playlist focus\n"
    "   a                 toggle spectrum analyzer\n"
    "   d                 toggle show folder names\n"
    "   e                 enqueue selected track\n"
    "   E                 unenqueue selected track\n"
#ifdef HAS_GUI
    "   f                 toggle fullscreen (lyrics/cdg)\n"
    "   k                 toggle CDG karaoke window\n"
    "   l                 toggle lyrics view\n"
    "   L                 refetch lyrics (bypass cache)\n"
#endif
    "   s                 toggle shuffle on/off\n"
    "   t                 external tag editor\n"
#ifdef HAS_GUI
    "   w                 toggle lyrics window / terminal lyrics\n"
    "   ,                 lyrics font smaller\n"
    "   .                 lyrics font larger\n"
    "   ;                 lyrics font reset\n"
#endif
    "\n"
    "Scrobble Indicators:\n"
    "   _                 now playing sent to last.fm\n"
    "   ^                 scrobbled to last.fm\n"
    "   ~                 not scrobbled (missing artist/title tags)\n"
    "   !                 scrobbling failed\n"
    "\n"
    "Config Path Linux:\n"
    "   ~/.config/nope/namp.conf\n"
    "\n"
    "Config Path macOS:\n"
    "   ~/Library/Preferences/se.nope.namp.plist\n"
    "\n"
    "Color Config Path Linux:\n"
    "   ~/.config/nope/namp/color.conf\n"
    "\n"
    "Color Config Path macOS:\n"
    "   ~/Library/Preferences/nope/namp/color.conf\n"
    "\n"
#ifdef HAS_GUI
    "Cache Path Linux:\n"
    "   ~/.cache/nope/namp/\n"
    "\n"
    "Cache Path macOS:\n"
    "   ~/Library/Caches/nope/namp/\n"
    "\n"
#endif
    "Report bugs at https://github.com/d99kris/namp/\n"
    "\n"
    ;
}

static void ShowVersion()
{
  std::cout <<
    "namp v" VERSION "\n"
    "\n"
    "Copyright (C) 2015-2025 Kristofer Berggren\n"
    "This is free software; see the source for copying\n"
    "conditions. There is NO warranty; not even for\n"
    "MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.\n"
    "\n"
    "Written by Kristofer Berggren.\n"
    ;
}

void InitStdErrRedirect(const std::string& p_Path)
{
  s_NewStdErr = open(p_Path.c_str(), O_RDWR | O_CREAT | O_APPEND, S_IRUSR | S_IWUSR);
  if (s_NewStdErr != -1)
  {
    s_OrgStdErr = dup(fileno(stderr));
    dup2(s_NewStdErr, fileno(stderr));
  }
}

void CleanupStdErrRedirect()
{
  if (s_NewStdErr != -1)
  {
    fflush(stderr);
    close(s_NewStdErr);
    dup2(s_OrgStdErr, fileno(stderr));
    close(s_OrgStdErr);
  }
}
