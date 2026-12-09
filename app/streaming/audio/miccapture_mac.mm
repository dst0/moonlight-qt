// secure-desktop-stream: macOS microphone capture with AVAudioEngine (DESIGN.md section 7.4).
//
// SDL audio capture is not used because the SDL audio renderer owns SDL's audio subsystem
// initialization. AVAudioEngine gives us Apple's voice processing (echo cancellation, so the
// host's audio played on this Mac is not sent back to the host).
//
// This file is compiled without ARC (like the rest of moonlight-qt's Objective-C++).

#include "miccapture.h"

#include <SDL.h>

#include "miccapture_format_mac.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <dispatch/dispatch.h>
#include <memory>
#include <mutex>

namespace {

struct CaptureState
{
    std::mutex lock;
    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};
    std::atomic<uint64_t> restartGeneration{0};
    bool echoCancellation = false;
    MicCaptureSource::SampleCallback callback;
    AVAudioEngine* engine = nil;
    AVAudioConverter* converter = nil;
    AVAudioFormat* outputFormat = nil;
    id<NSObject> configObserver = nil;
    id<NSObject> activity = nil;
    bool tapInstalled = false;
};

void detachObserver(CaptureState& st)
{
    id<NSObject> obs = nil;
    {
        std::lock_guard<std::mutex> lock(st.lock);
        obs = st.configObserver;
        st.configObserver = nil;
    }
    if (obs != nil) {
        [[NSNotificationCenter defaultCenter] removeObserver:obs];
        [obs release];
    }
}

// Must be called with st.lock held.
void endActivityLocked(CaptureState& st)
{
    if (st.activity != nil) {
        [[NSProcessInfo processInfo] endActivity:st.activity];
        [st.activity release];
        st.activity = nil;
    }
}

// Must be called with st.lock held. Preserves st.callback and st.activity.
void tearDownEngineLocked(CaptureState& st)
{
    st.running.store(false);
    if (st.configObserver != nil) {
        [[NSNotificationCenter defaultCenter] removeObserver:st.configObserver];
        [st.configObserver release];
        st.configObserver = nil;
    }
    if (st.engine != nil) {
        if (st.tapInstalled) {
            // Removing the tap waits for an in-flight tap block to finish
            [st.engine.inputNode removeTapOnBus:0];
            st.tapInstalled = false;
        }
        [st.engine stop];
        [st.engine release];
        st.engine = nil;
    }
    if (st.converter != nil) {
        [st.converter release];
        st.converter = nil;
    }
    if (st.outputFormat != nil) {
        [st.outputFormat release];
        st.outputFormat = nil;
    }
}

// Runs on AVAudioEngine's tap thread (not the real-time IO thread)
void convertAndDeliver(CaptureState& st, AVAudioPCMBuffer* buffer)
{
    @autoreleasepool {
        if (!st.running.load() || buffer == nil || buffer.frameLength == 0 || buffer.format.sampleRate <= 0) {
            return;
        }

        double ratio = st.outputFormat.sampleRate / buffer.format.sampleRate;
        AVAudioFrameCount capacity = (AVAudioFrameCount)std::ceil(buffer.frameLength * ratio) + 64;
        AVAudioPCMBuffer* converted = [[AVAudioPCMBuffer alloc] initWithPCMFormat:st.outputFormat frameCapacity:capacity];
        if (converted == nil) {
            return;
        }

        __block BOOL consumed = NO;
        NSError* error = nil;
        AVAudioConverterOutputStatus status =
            [st.converter convertToBuffer:converted
                                    error:&error
                       withInputFromBlock:^AVAudioBuffer*(AVAudioPacketCount packetCount, AVAudioConverterInputStatus* inputStatus) {
                           (void)packetCount;
                           if (consumed) {
                               *inputStatus = AVAudioConverterInputStatus_NoDataNow;
                               return nil;
                           }
                           consumed = YES;
                           *inputStatus = AVAudioConverterInputStatus_HaveData;
                           return buffer;
                       }];

        if (status != AVAudioConverterOutputStatus_Error && converted.frameLength > 0 && st.callback) {
            st.callback(converted.floatChannelData[0], (int)converted.frameLength);
        }
        [converted release];
    }
}

void scheduleRestart(std::weak_ptr<CaptureState> weakSt, uint64_t expectedGen, int attempt, int delayMs);
bool startEngineLocked(const std::shared_ptr<CaptureState>& st, bool allowVoiceProcessing, uint64_t* expectedGen = nullptr);

// Must be called with st->lock held inside an @autoreleasepool.
bool tearDownAndFallbackToRawLocked(const std::shared_ptr<CaptureState>& st,
                                    bool allowVoiceProcessing,
                                    uint64_t* expectedGen)
{
    tearDownEngineLocked(*st);
    if (allowVoiceProcessing) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Microphone: voice-processed capture failed; falling back to raw capture");
        // Invalidate any config-change restart queued during the failed VPIO attempt
        // before raw capture installs its own observer.
        const uint64_t fallbackGen = st->restartGeneration.fetch_add(1) + 1;
        if (expectedGen != nullptr) {
            *expectedGen = fallbackGen;
        }
        return startEngineLocked(st, false, expectedGen);
    }
    return false;
}

// Must be called with st->lock held inside an @autoreleasepool.
bool startEngineLocked(const std::shared_ptr<CaptureState>& st, bool allowVoiceProcessing, uint64_t* expectedGen)
{
    if (st->stopping.load()) {
        return false;
    }

    st->engine = [[AVAudioEngine alloc] init];
    AVAudioInputNode* input = st->engine.inputNode;

    const AVAudioChannelCount deviceChannels = [input inputFormatForBus:0].channelCount;
    if (allowVoiceProcessing) {
        NSError* error = nil;
        if (![input setVoiceProcessingEnabled:YES error:&error]) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Microphone: voice processing unavailable: %s",
                        error.localizedDescription.UTF8String);
        }
#if defined(__MAC_14_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
        else if (@available(macOS 14.0, *)) {
            // Keep the stream audio (and everything else) at full volume while talking
            AVAudioVoiceProcessingOtherAudioDuckingConfiguration ducking;
            ducking.enableAdvancedDucking = NO;
            ducking.duckingLevel = AVAudioVoiceProcessingOtherAudioDuckingLevelMin;
            input.voiceProcessingOtherAudioDuckingConfiguration = ducking;
        }
#endif
    }

    const bool voiceProcessingActive = input.voiceProcessingEnabled;

    // Query the format after enabling voice processing, which can change it
    AVAudioFormat* inputFormat = [input outputFormatForBus:0];
    if (inputFormat.sampleRate <= 0 || inputFormat.channelCount == 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Microphone: no input device available");
        return tearDownAndFallbackToRawLocked(st, allowVoiceProcessing, expectedGen);
    }

    st->outputFormat = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
                                                        sampleRate:48000
                                                          channels:1
                                                       interleaved:NO];
    st->converter = newMacMicConverter(inputFormat, st->outputFormat,
                                       voiceProcessingActive, deviceChannels);
    if (st->converter == nil) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Microphone: no converter from %.0f Hz / %u ch",
                    inputFormat.sampleRate, (unsigned)inputFormat.channelCount);
        return tearDownAndFallbackToRawLocked(st, allowVoiceProcessing, expectedGen);
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Microphone: capturing %.0f Hz / %u ch, voice processing %s",
                inputFormat.sampleRate, (unsigned)inputFormat.channelCount,
                voiceProcessingActive ? "on" : "off");

    // ~20 ms taps at the device rate; CoreAudio may choose a different size
    AVAudioFrameCount bufferSize = (AVAudioFrameCount)(inputFormat.sampleRate / 50);
    CaptureState* rawSt = st.get();
    AVAudioNodeTapBlock tapBlock = ^(AVAudioPCMBuffer* buffer, AVAudioTime* when) {
        (void)when;
        convertAndDeliver(*rawSt, buffer);
    };
#if defined(__MAC_27_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    if (@available(macOS 27.0, *)) {
        NSError* tapError = nil;
        if (![input installTapOnBus:0 bufferSize:bufferSize format:inputFormat error:&tapError block:tapBlock]) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Microphone: couldn't install the input tap: %s",
                        tapError.localizedDescription.UTF8String);
            return tearDownAndFallbackToRawLocked(st, allowVoiceProcessing, expectedGen);
        }
    }
    else
#endif
    {
        @try {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [input installTapOnBus:0 bufferSize:bufferSize format:inputFormat block:tapBlock];
#pragma clang diagnostic pop
        }
        @catch (NSException* ex) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Microphone: input tap threw exception (%s): %s",
                        ex.name.UTF8String, ex.reason.UTF8String);
            return tearDownAndFallbackToRawLocked(st, allowVoiceProcessing, expectedGen);
        }
    }
    st->tapInstalled = true;

    [st->engine prepare];
    NSError* error = nil;
    if (![st->engine startAndReturnError:&error] || !st->engine.isRunning) {
        if (error != nil) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Microphone: AVAudioEngine failed to start: %s",
                        error.localizedDescription.UTF8String);
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Microphone: AVAudioEngine did not enter running state");
        }
        return tearDownAndFallbackToRawLocked(st, allowVoiceProcessing, expectedGen);
    }

    std::weak_ptr<CaptureState> weakSt = st;
    const uint64_t observerGen = st->restartGeneration.load();
    st->configObserver = [[[NSNotificationCenter defaultCenter]
        addObserverForName:AVAudioEngineConfigurationChangeNotification
                    object:st->engine
                     queue:nil
                usingBlock:^(NSNotification* note) {
                    (void)note;
                    auto s = weakSt.lock();
                    if (!s || s->stopping.load()) {
                        return;
                    }
                    uint64_t currentGen = observerGen;
                    if (!s->restartGeneration.compare_exchange_strong(currentGen, observerGen + 1)) {
                        return;
                    }
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Microphone: audio configuration changed; scheduling capture restart");
                    scheduleRestart(weakSt, observerGen + 1, 0, 150);
                }] retain];

    if (st->stopping.load()) {
        tearDownEngineLocked(*st);
        return false;
    }

    if (!st->engine.isRunning) {
        uint64_t currentGen = observerGen;
        if (st->restartGeneration.compare_exchange_strong(currentGen, observerGen + 1)) {
            if (expectedGen != nullptr) {
                *expectedGen = observerGen + 1;
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Microphone: engine stopped before observer registration; scheduling capture restart");
            scheduleRestart(weakSt, observerGen + 1, 0, 150);
        }
    }

    st->running.store(true);
    return true;
}

void scheduleRestart(std::weak_ptr<CaptureState> weakSt, uint64_t expectedGen, int attempt, int delayMs)
{
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(delayMs) * NSEC_PER_MSEC),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                   ^{
                       @autoreleasepool {
                           auto s = weakSt.lock();
                           if (!s || s->stopping.load() || s->restartGeneration.load() != expectedGen) {
                               return;
                           }

                           id<NSObject> obs = nil;
                           {
                               std::lock_guard<std::mutex> lock(s->lock);
                               if (s->stopping.load() || s->restartGeneration.load() != expectedGen) {
                                   return;
                               }
                               obs = s->configObserver;
                               s->configObserver = nil;
                           }
                           if (obs != nil) {
                               [[NSNotificationCenter defaultCenter] removeObserver:obs];
                               [obs release];
                           }

                           std::lock_guard<std::mutex> lock(s->lock);
                           if (s->stopping.load() || s->restartGeneration.load() != expectedGen) {
                               return;
                           }

                           tearDownEngineLocked(*s);

                           uint64_t activeGen = expectedGen;
                           if (startEngineLocked(s, s->echoCancellation, &activeGen)) {
                               SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                           "Microphone: capture restarted after audio configuration change");
                               return;
                           }

                           if (attempt < 5 && !s->stopping.load() && s->restartGeneration.load() == activeGen) {
                               const int nextDelayMs = std::min(250 << attempt, 2000);
                               scheduleRestart(weakSt, activeGen, attempt + 1, nextDelayMs);
                           }
                           else if (!s->stopping.load() && s->restartGeneration.load() == activeGen) {
                               endActivityLocked(*s);
                               SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                           "Microphone: could not restart capture after audio configuration change");
                           }
                       }
                   });
}

class AVAudioEngineMicSource : public MicCaptureSource
{
public:
    explicit AVAudioEngineMicSource(bool echoCancellation)
        : m_State(std::make_shared<CaptureState>())
    {
        m_State->echoCancellation = echoCancellation;
    }

    ~AVAudioEngineMicSource() override
    {
        stop();
    }

    bool start(SampleCallback callback) override
    { @autoreleasepool {
        std::lock_guard<std::mutex> lock(m_State->lock);
        if (m_State->running.load()) {
            return true;
        }

        m_State->stopping.store(false);
        m_State->restartGeneration.fetch_add(1);
        m_State->callback = std::move(callback);

        if (m_State->activity == nil) {
            m_State->activity = [[[NSProcessInfo processInfo]
                beginActivityWithOptions:(NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical)
                                  reason:@"Microphone capture for streaming"] retain];
        }

        if (!startEngineLocked(m_State, m_State->echoCancellation)) {
            m_State->restartGeneration.fetch_add(1);
            endActivityLocked(*m_State);
            m_State->callback = nullptr;
            return false;
        }

        return true;
    }}

    void stop() override
    { @autoreleasepool {
        m_State->stopping.store(true);
        m_State->restartGeneration.fetch_add(1);
        detachObserver(*m_State);

        std::lock_guard<std::mutex> lock(m_State->lock);
        m_State->stopping.store(true);
        m_State->restartGeneration.fetch_add(1);
        tearDownEngineLocked(*m_State);
        endActivityLocked(*m_State);
        m_State->callback = nullptr;
    }}

    const char* name() const override
    {
        return "AVAudioEngine";
    }

private:
    std::shared_ptr<CaptureState> m_State;
};

}

std::unique_ptr<MicCaptureSource> createPlatformMicCaptureSource(bool echoCancellation)
{
    return std::make_unique<AVAudioEngineMicSource>(echoCancellation);
}

namespace MicPermission
{
    Status status()
    {
        switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]) {
        case AVAuthorizationStatusAuthorized:
            return Status::Authorized;
        case AVAuthorizationStatusNotDetermined:
            return Status::NotDetermined;
        case AVAuthorizationStatusDenied:
        case AVAuthorizationStatusRestricted:
        default:
            return Status::Denied;
        }
    }

    void request(std::function<void(bool granted)> callback)
    {
        if (status() != Status::NotDetermined) {
            if (callback) {
                callback(status() == Status::Authorized);
            }
            return;
        }

        // The block copies the std::function; it is released with the block
        auto* heapCallback = new std::function<void(bool)>(std::move(callback));
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
            if (*heapCallback) {
                (*heapCallback)(granted == YES);
            }
            delete heapCallback;
        }];
    }
}
