#include "StarMainApplication.hpp"
#include "StarLogging.hpp"
#include "StarHangWatchdog.hpp"
#include "StarSignalHandler.hpp"
#include "StarTickRateMonitor.hpp"
#include "StarThread.hpp"
#include "StarFile.hpp"
#include "StarMathCommon.hpp"
#include "StarRenderer_opengl.hpp"
#include "StarPlatformServices_pc.hpp"

#include <vitaGL.h>

#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/audioout.h>
#include <psp2/display.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <thread>
#include <vector>

// Memory layout knobs read by the vitasdk runtime before main() runs.
//
// Without _newlib_heap_size_user newlib reserves a fixed 128 MB heap, which is
// far too small for Starbound (code, the asset index, JSON and Lua alone go
// past it). 256 MB only fits with the extended memory budget, which
// scripts/vita/package_vpk.sh enables with ATTRIBUTE2=12 in param.sfo.
//
// Without _pthread_stack_default_user every std::thread / Star::Thread gets a
// 32 KB stack (Star::Thread calls pthread_create with NULL attributes), which
// overflows as soon as the asset loader threads parse JSON or a world server
// thread runs Lua.
extern "C" {
unsigned int _newlib_heap_size_user = 256 * 1024 * 1024;
unsigned int _pthread_stack_default_user = 1 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 2 * 1024 * 1024;
}

namespace Star {

// The Vita display is fixed at 960x544.
static const Vec2U VitaScreenSize(960, 544);

// Front touch panel resolution.
static const int VitaTouchWidth = 1920;
static const int VitaTouchHeight = 1024;

// Audio output buffer size in samples per channel (~23ms at 44.1kHz).
// Must be a multiple of 64 and between SCE_AUDIO_MIN_LEN and SCE_AUDIO_MAX_LEN.
static const int VitaAudioSamples = 1024;

// vitaGL takes all free user RAM except this much for its own pools. The rest
// has to cover thread stacks (1 MB each, see above) for threads that start
// after vglInit, such as the universe server, world server and audio threads.
static const int VitaRamThreshold = 32 * 1024 * 1024;

class VitaPlatform {
public:
  VitaPlatform(ApplicationUPtr application, StringList cmdLineArgs) {
    m_application = std::move(application);

    // extract application path from command line args
    String applicationPath = cmdLineArgs.first();
    cmdLineArgs = cmdLineArgs.slice(1);

    StringList platformArguments;
    eraseWhere(cmdLineArgs, [&platformArguments](String& argument) {
      if (argument.beginsWith("+platform")) {
        platformArguments.append(std::move(argument));
        return true;
      }
      return false;
    });

    // The Vita process starts with the application's own mount as the working
    // directory, but make it explicit so that sbinit.config and relative
    // asset paths resolve inside the vpk.
    File::changeDirectory("app0:");

    m_signalHandler.setHandleInterrupt(true);
    m_signalHandler.setHandleFatal(true);

    try {
      Logger::info("Application: startup...");
      m_application->startup(cmdLineArgs);
    } catch (std::exception const& e) {
      throw ApplicationException("Application threw exception during startup", e);
    }

    m_platformServices = PcPlatformServices::create(applicationPath, platformArguments);
    if (!m_platformServices)
      Logger::info("Application: No platform services available");

    Logger::info("Application: Initializing vitaGL");
    // vglInit* does not report success: it returns GL_TRUE only when the
    // requested resolution was larger than the display allows and had to be
    // lowered, and GL_FALSE otherwise (including after a normal init).
    if (vglInitExtended(0, VitaScreenSize[0], VitaScreenSize[1], VitaRamThreshold, SCE_GXM_MULTISAMPLE_NONE))
      Logger::warn("Application: vitaGL fell back to a lower framebuffer resolution");

    m_eglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);

    Logger::info("Application: Initializing controller input");
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);

    Logger::info("Application: Opening audio device");
    m_audioPort = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, VitaAudioSamples, 44100, SCE_AUDIO_OUT_MODE_STEREO);
    if (m_audioPort < 0) {
      Logger::error("Application: Could not open audio device, no sound available!");
    } else {
      Logger::info("Application: Opened default audio device with 44.1khz / 16 bit stereo audio");
      startAudioThread();
    }

    m_renderer = make_shared<OpenGlRenderer>();
    m_renderer->setScreenSize(VitaScreenSize);
  }

  ~VitaPlatform() {
    stopAudioThread();

    if (m_audioPort >= 0)
      sceAudioOutReleasePort(m_audioPort);

    m_renderer.reset();

    if (m_eglDisplay)
      eglTerminate(m_eglDisplay);
  }

  typedef std::function<void(uint8_t*, int)> AudioCallback;

  bool openAudioInputDevice(uint32_t deviceId, int freq, int channels, AudioCallback callback) {
    // No microphone support on Vita yet.
    _unused(deviceId);
    _unused(freq);
    _unused(channels);
    _unused(callback);
    return false;
  }

  bool closeAudioInputDevice() {
    return false;
  }

  void run() {
    try {
      Logger::info("Application: initialization...");
      m_application->applicationInit(make_shared<Controller>(this));

      Logger::info("Application: renderer initialization...");
      m_application->renderInit(m_renderer);

      Logger::info("Application: main update loop...");

      m_updateTicker.reset();
      m_renderTicker.reset();

      bool quit = false;
      bool firstFramePresented = false;
      HangWatchdog::start();
      while (true) {
        HangWatchdog::stage("loop: processEvents");
        for (auto const& event : processEvents())
          m_application->processInput(event);

        HangWatchdog::stage("loop: platformServices");
        if (m_platformServices)
          m_platformServices->update();

        int updatesBehind = max<int>(round(m_updateTicker.ticksBehind()), 1);
        updatesBehind = min<int>(updatesBehind, m_maxFrameSkip + 1);
        for (int i = 0; i < updatesBehind; ++i) {
          HangWatchdog::stage("loop: update");
          m_application->update();
          m_updateRate = m_updateTicker.tick();
        }

        HangWatchdog::stage("loop: startFrame");
        m_renderer->startFrame();
        HangWatchdog::stage("loop: render");
        m_application->render();
        HangWatchdog::stage("loop: finishFrame");
        m_renderer->finishFrame();

        HangWatchdog::stage("loop: vglSwapBuffers");
        vglSwapBuffers(GL_FALSE);
        HangWatchdog::stage("loop: frame done");
        m_renderRate = m_renderTicker.tick();

        if (!firstFramePresented) {
          firstFramePresented = true;
          Logger::info("Application: first frame presented");
        }

        if (m_quitRequested) {
          Logger::info("Application: quit requested");
          quit = true;
        }

        if (m_signalHandler.interruptCaught()) {
          Logger::info("Application: Interrupt caught");
          quit = true;
        }

        if (quit) {
          Logger::info("Application: quitting...");
          break;
        }

        int64_t spareMilliseconds = round(m_updateTicker.spareTime() * 1000);
        HangWatchdog::stage("loop: sleep");
        if (spareMilliseconds > 0)
          Thread::sleepPrecise(spareMilliseconds);
      }
      HangWatchdog::stop();
    } catch (std::exception const& e) {
      Logger::error("Application: exception thrown!");
      fatalException(e, true);
    }

    try {
      Logger::info("Application: shutdown...");
      m_application->shutdown();
    } catch (std::exception const& e) {
      Logger::error("Application: threw exception during shutdown: {}", outputException(e, true));
    }

    stopAudioThread();

    m_application.reset();
  }

private:
  struct Controller : public ApplicationController {
    Controller(VitaPlatform* parent)
      : parent(parent) {}

    bool hasClipboard() override {
      return false;
    }

    Maybe<String> getClipboard() override {
      return Maybe<String>();
    }

    bool setClipboard(String text) override {
      _unused(text);
      return false;
    }

    bool setClipboardData(StringMap<ByteArray> data) override {
      _unused(data);
      return false;
    }

    bool setClipboardImage(Image const& image, ByteArray* png, String const* path) override {
      _unused(image);
      _unused(png);
      _unused(path);
      return false;
    }

    bool setClipboardFile(String const& path) override {
      _unused(path);
      return false;
    }

    bool isFocused() const override {
      return true;
    }

    void setTargetUpdateRate(float targetUpdateRate) override {
      parent->m_updateTicker.setTargetTickRate(targetUpdateRate);
    }

    void setUpdateTrackWindow(float updateTrackWindow) override {
      parent->m_updateTicker.setWindow(updateTrackWindow);
    }

    void setMaxFrameSkip(unsigned maxFrameSkip) override {
      parent->m_maxFrameSkip = maxFrameSkip;
    }

    void setApplicationTitle(String title) override {
      parent->m_windowTitle = std::move(title);
    }

    void setFullscreenWindow(Vec2U fullScreenResolution) override {
      // The Vita display is always 960x544 fullscreen.
      if (fullScreenResolution != VitaScreenSize)
        Logger::warn("Application: Requested fullscreen resolution {}x{} does not match the Vita display {}x{}",
          fullScreenResolution[0], fullScreenResolution[1], VitaScreenSize[0], VitaScreenSize[1]);

      parent->m_windowMode = WindowMode::Fullscreen;
      parent->m_windowSize = VitaScreenSize;
      parent->m_renderer->setScreenSize(VitaScreenSize);
      parent->m_application->windowChanged(parent->m_windowMode, parent->m_windowSize);
    }

    void setNormalWindow(Vec2U windowSize) override {
      _unused(windowSize);
      // Fixed fullscreen on Vita.
    }

    void setMaximizedWindow() override {
      // Fixed fullscreen on Vita.
    }

    void setBorderlessWindow() override {
      // Fixed fullscreen on Vita.
    }

    void setVSyncEnabled(bool vSync) override {
      if (parent->m_windowVSync != vSync) {
        eglSwapInterval(parent->m_eglDisplay, vSync ? 1 : 0);
        parent->m_windowVSync = vSync;
      }
    }

    void setCursorVisible(bool cursorVisible) override {
      parent->m_cursorVisible = cursorVisible;
    }

    void setCursorPosition(Vec2I cursorPosition) override {
      // The cursor is driven by touch input on Vita.
      _unused(cursorPosition);
    }

    void setCursorHardware(bool cursorHardware) override {
      parent->m_cursorHardware = cursorHardware;
    }

    bool setCursorImage(const String& id, const ImageConstPtr& image, unsigned scale, const Vec2I& offset) override {
      // No hardware cursor support; the cursor is rendered as a GUI element instead.
      _unused(id);
      _unused(image);
      _unused(scale);
      _unused(offset);
      return false;
    }

    void setAcceptingTextInput(bool acceptingTextInput) override {
      // IME support is not implemented yet; chat input will not work.
      parent->m_acceptingTextInput = acceptingTextInput;
    }

    void setTextArea(Maybe<pair<RectI, int>> area) override {
      _unused(area);
    }

    AudioFormat enableAudio() override {
      parent->m_audioEnabled = true;
      return AudioFormat{44100, 2};
    }

    void disableAudio() override {
      parent->m_audioEnabled = false;
    }

    bool openAudioInputDevice(uint32_t deviceId, int freq, int channels, AudioCallback callback) override {
      return parent->openAudioInputDevice(deviceId, freq, channels, callback);
    }

    bool closeAudioInputDevice() override {
      return parent->closeAudioInputDevice();
    }

    float updateRate() const override {
      return parent->m_updateRate;
    }

    float renderFps() const override {
      return parent->m_renderRate;
    }

    float getDisplayScale() const override {
      return 1.0f;
    }

    StatisticsServicePtr statisticsService() const override {
      if (parent->m_platformServices)
        return parent->m_platformServices->statisticsService();
      return {};
    }

    P2PNetworkingServicePtr p2pNetworkingService() const override {
      if (parent->m_platformServices)
        return parent->m_platformServices->p2pNetworkingService();
      return {};
    }

    UserGeneratedContentServicePtr userGeneratedContentService() const override {
      if (parent->m_platformServices)
        return parent->m_platformServices->userGeneratedContentService();
      return {};
    }

    DesktopServicePtr desktopService() const override {
      if (parent->m_platformServices)
        return parent->m_platformServices->desktopService();
      return {};
    }

    void quit() override {
      parent->m_quitRequested = true;
    }

    VitaPlatform* parent;
  };

  void startAudioThread() {
    m_audioThreadRunning = true;
    m_audioThread = std::thread([this]() {
      // sceAudioOutOutput expects len * channels interleaved S16 samples.
      std::vector<int16_t> buffer(VitaAudioSamples * 2);
      while (m_audioThreadRunning) {
        if (m_audioEnabled) {
          m_application->getAudioData(buffer.data(), VitaAudioSamples);
        } else {
          std::fill(buffer.begin(), buffer.end(), 0);
        }

        if (sceAudioOutOutput(m_audioPort, buffer.data()) < 0) {
          Logger::error("Application: Audio output error");
          break;
        }
      }
    });
  }

  void stopAudioThread() {
    if (m_audioThread.joinable()) {
      m_audioThreadRunning = false;
      m_audioThread.join();
    }
  }

  // Translates the Vita controller state into Star InputEvents. Buttons are
  // reported both as key events (which the keybinding system uses for all
  // actions) and as controller events (for controller bindings).
  List<InputEvent> processEvents() {
    List<InputEvent> inputEvents;

    processController(inputEvents);
    processTouch(inputEvents);

    return inputEvents;
  }

  void processController(List<InputEvent>& inputEvents) {
    SceCtrlData ctrl;
    if (sceCtrlReadBufferPositive(0, &ctrl, 1) <= 0)
      return;

    uint32_t buttons = ctrl.buttons;
    uint32_t pressed = buttons & ~m_prevButtons;
    uint32_t released = m_prevButtons & ~buttons;

    auto emitButton = [&](uint32_t mask, Maybe<Key> key, Maybe<ControllerButton> controllerButton) {
      if (pressed & mask) {
        if (key)
          inputEvents.append(KeyDownEvent{*key, KeyMod::NoMod});
        if (controllerButton)
          inputEvents.append(ControllerButtonDownEvent{0, *controllerButton});
      }
      if (released & mask) {
        if (key)
          inputEvents.append(KeyUpEvent{*key});
        if (controllerButton)
          inputEvents.append(ControllerButtonUpEvent{0, *controllerButton});
      }
    };

    // D-pad: movement (WASD) + arrows for UI + controller D-pad events.
    auto emitDpad = [&](uint32_t mask, Key moveKey, Key arrowKey, ControllerButton controllerButton) {
      if (pressed & mask) {
        inputEvents.append(KeyDownEvent{moveKey, KeyMod::NoMod});
        inputEvents.append(KeyDownEvent{arrowKey, KeyMod::NoMod});
        inputEvents.append(ControllerButtonDownEvent{0, controllerButton});
      }
      if (released & mask) {
        inputEvents.append(KeyUpEvent{moveKey});
        inputEvents.append(KeyUpEvent{arrowKey});
        inputEvents.append(ControllerButtonUpEvent{0, controllerButton});
      }
    };
    emitDpad(SCE_CTRL_UP, Key::W, Key::Up, ControllerButton::DPadUp);
    emitDpad(SCE_CTRL_DOWN, Key::S, Key::Down, ControllerButton::DPadDown);
    emitDpad(SCE_CTRL_LEFT, Key::A, Key::Left, ControllerButton::DPadLeft);
    emitDpad(SCE_CTRL_RIGHT, Key::D, Key::Right, ControllerButton::DPadRight);

    // Face buttons: jump, interact, tech action, shift.
    emitButton(SCE_CTRL_CROSS, Key::Space, ControllerButton::A);
    emitButton(SCE_CTRL_SQUARE, Key::E, ControllerButton::X);
    emitButton(SCE_CTRL_TRIANGLE, Key::F, ControllerButton::Y);
    emitButton(SCE_CTRL_CIRCLE, Key::LShift, ControllerButton::B);

    // System buttons.
    emitButton(SCE_CTRL_START, Key::Escape, ControllerButton::Start);
    emitButton(SCE_CTRL_SELECT, Key::Tab, ControllerButton::Back);

    // Shoulders and stick clicks.
    emitButton(SCE_CTRL_L1, Maybe<Key>(), ControllerButton::LeftShoulder);
    emitButton(SCE_CTRL_R1, Maybe<Key>(), ControllerButton::RightShoulder);
    emitButton(SCE_CTRL_L3, Maybe<Key>(), ControllerButton::LeftStick);
    emitButton(SCE_CTRL_R3, Maybe<Key>(), ControllerButton::RightStick);

    // Vita-friendly mouse buttons: R1/R trigger = left click, L1/L trigger = right click.
    auto emitMouseButton = [&](bool pressedNow, bool& prev, MouseButton button) {
      if (pressedNow != prev) {
        prev = pressedNow;
        if (pressedNow)
          inputEvents.append(MouseButtonDownEvent{button, m_cursorPos});
        else
          inputEvents.append(MouseButtonUpEvent{button, m_cursorPos});
      }
    };
    emitMouseButton((buttons & (SCE_CTRL_R1 | SCE_CTRL_RTRIGGER)) != 0, m_prevMouseLeft, MouseButton::Left);
    emitMouseButton((buttons & (SCE_CTRL_L1 | SCE_CTRL_LTRIGGER)) != 0, m_prevMouseRight, MouseButton::Right);

    m_prevButtons = buttons;

    // Analog sticks: normalized to [-1, 1] with the SDL sign convention
    // (negative is left/up). The game reads these for analog movement when
    // controllerInput is enabled.
    emitStickAxis(inputEvents, ControllerAxis::LeftX, ctrl.lx, m_prevLx, m_prevLeftX);
    emitStickAxis(inputEvents, ControllerAxis::LeftY, ctrl.ly, m_prevLy, m_prevLeftY);
    emitStickAxis(inputEvents, ControllerAxis::RightX, ctrl.rx, m_prevRx, m_prevRightX);
    emitStickAxis(inputEvents, ControllerAxis::RightY, ctrl.ry, m_prevRy, m_prevRightY);

    // Triggers are digital on the Vita; report them as axes.
    emitTriggerAxis(inputEvents, ControllerAxis::TriggerLeft, ctrl.buttons & SCE_CTRL_LTRIGGER, m_prevTriggerLeft);
    emitTriggerAxis(inputEvents, ControllerAxis::TriggerRight, ctrl.buttons & SCE_CTRL_RTRIGGER, m_prevTriggerRight);

    // Right stick also drives a virtual cursor for menus/aiming.
    if (std::abs(m_prevRightX) > 0.001f || std::abs(m_prevRightY) > 0.001f) {
      float speed = 10.0f;
      Vec2F next = m_cursorPos + Vec2F(m_prevRightX * speed, -m_prevRightY * speed);
      next[0] = clamp(next[0], 0.0f, (float)VitaScreenSize[0] - 1.0f);
      next[1] = clamp(next[1], 0.0f, (float)VitaScreenSize[1] - 1.0f);
      if (next != m_cursorPos) {
        auto delta = next - m_cursorPos;
        m_cursorPos = next;
        inputEvents.append(MouseMoveEvent{delta, m_cursorPos});
      }
    }
  }

  void emitStickAxis(List<InputEvent>& inputEvents, ControllerAxis axis, uint8_t raw, uint8_t& prevRaw, float& prevValue) {
    prevRaw = raw;

    float value = 0.0f;
    int centered = (int)raw - 128;
    if (abs(centered) > 12) // dead zone around the stick center
      value = clamp(centered / 127.0f, -1.0f, 1.0f);

    if (value != prevValue) {
      prevValue = value;
      inputEvents.append(ControllerAxisEvent{0, axis, value});
    }
  }

  void emitTriggerAxis(List<InputEvent>& inputEvents, ControllerAxis axis, uint32_t pressed, bool& prevPressed) {
    bool isPressed = pressed != 0;
    if (isPressed != prevPressed) {
      prevPressed = isPressed;
      inputEvents.append(ControllerAxisEvent{0, axis, isPressed ? 1.0f : 0.0f});
    }
  }

  // The front touch panel acts as a mouse: dragging moves the cursor,
  // pressing is a left click. Coordinates are scaled from the 1920x1024
  // touch panel to the 960x544 screen with a flipped Y axis (Starbound uses
  // a bottom-left origin).
  void processTouch(List<InputEvent>& inputEvents) {
    SceTouchData touch;
    if (sceTouchRead(SCE_TOUCH_PORT_FRONT, &touch, 1) >= 0 && touch.reportNum > 0) {
      auto const& report = touch.report[0];
      Vec2F position {
        (float)report.x * VitaScreenSize[0] / VitaTouchWidth,
        (float)VitaScreenSize[1] - (float)report.y * VitaScreenSize[1] / VitaTouchHeight
      };

      if (!m_touchActive) {
        m_touchActive = true;
        m_cursorPos = position;
        inputEvents.append(MouseButtonDownEvent{MouseButton::Left, position});
      } else {
        auto delta = position - m_touchPosition;
        m_cursorPos = position;
        inputEvents.append(MouseMoveEvent{delta, position});
      }

      m_touchPosition = position;
    } else if (m_touchActive) {
      m_touchActive = false;
      inputEvents.append(MouseButtonUpEvent{MouseButton::Left, m_touchPosition});
    }
  }

  SignalHandler m_signalHandler;

  TickRateApproacher m_updateTicker = TickRateApproacher(60.0f, 1.0f);
  float m_updateRate = 0.0f;
  TickRateMonitor m_renderTicker = TickRateMonitor(1.0f);
  float m_renderRate = 0.0f;

  EGLDisplay m_eglDisplay = nullptr;

  int m_audioPort = -1;
  std::thread m_audioThread;
  std::atomic<bool> m_audioThreadRunning {false};

  uint32_t m_prevButtons = 0;
  uint8_t m_prevLx = 128, m_prevLy = 128, m_prevRx = 128, m_prevRy = 128;
  float m_prevLeftX = 0.0f, m_prevLeftY = 0.0f, m_prevRightX = 0.0f, m_prevRightY = 0.0f;
  bool m_prevTriggerLeft = false, m_prevTriggerRight = false;

  bool m_touchActive = false;
  Vec2F m_touchPosition;

  // Virtual cursor driven by right stick / touch for Vita gamepad play.
  Vec2F m_cursorPos = Vec2F(VitaScreenSize[0] / 2.0f, VitaScreenSize[1] / 2.0f);
  bool m_prevMouseLeft = false;
  bool m_prevMouseRight = false;

  Vec2U m_windowSize = VitaScreenSize;
  WindowMode m_windowMode = WindowMode::Fullscreen;

  String m_windowTitle = "Starbound";
  bool m_windowVSync = true;
  unsigned m_maxFrameSkip = 5;
  bool m_cursorVisible = true;
  bool m_cursorHardware = true;
  bool m_acceptingTextInput = false;
  std::atomic<bool> m_audioEnabled {false};
  bool m_quitRequested = false;

  OpenGlRendererPtr m_renderer;
  ApplicationUPtr m_application;
  PcPlatformServicesUPtr m_platformServices;
};

int runMainApplication(ApplicationUPtr application, StringList cmdLineArgs) {
  try {
    {
      VitaPlatform platform(std::move(application), std::move(cmdLineArgs));
      platform.run();
    }
    Logger::info("Application: stopped gracefully");
    return 0;
  } catch (std::exception const& e) {
    fatalException(e, true);
  } catch (...) {
    fatalError("Unknown Exception", true);
  }
  return 1;
}

}
