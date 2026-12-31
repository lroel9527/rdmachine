// "RDMachine 麦克风测试": records from the RDMachine microphone while
// `rdmachine-microphone-probe feed` puts a computed sound in, and compares
// every sample (docs/microphone.md, 12). An application of its own, because
// recording needs the user's permission and that should not be asked for in
// the name of whatever started the test. Run it with listen.sh.
//
// It records from our own virtual device and cannot open another one
// (StartOurs, devices.h). Nothing it hears is kept.
#import <AVFoundation/AVFoundation.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "devices.h"
#include "tone.h"

using namespace rdm::microphone;

namespace {

struct Heard {
  std::atomic<uint64_t> right{0}, silent{0}, wrong{0}, silent_after{0};
  std::atomic<double> first{-1}, last{-1};  // positions of the first and last right sample
};

OSStatus Record(AudioObjectID, const AudioTimeStamp*, const AudioBufferList* in, const AudioTimeStamp* when, AudioBufferList*,
                const AudioTimeStamp*, void* user) {
  auto& h = *static_cast<Heard*>(user);
  const auto* p = static_cast<const float*>(in->mBuffers[0].mData);
  const UInt32 n = in->mBuffers[0].mDataByteSize / sizeof(float);
  uint64_t right = 0, silent = 0, wrong = 0;
  for (UInt32 i = 0; i < n; ++i) {
    const double at = when->mSampleTime + i;
    const float want = Tone(at);
    if (p[i] == want) {
      ++right;
      if (h.first < 0) h.first = at;
      h.last = at;
    } else if (p[i] == 0) {
      ++silent;
    } else {
      ++wrong;
    }
  }
  if (h.first >= 0) h.silent_after += silent;
  h.right += right, h.silent += silent, h.wrong += wrong;
  return noErr;
}

}  // namespace

int main(int argc, char** argv) {
  @autoreleasepool {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const double seconds = argc > 1 && std::atof(argv[1]) > 0 ? std::atof(argv[1]) : 3;
    dispatch_semaphore_t answered = dispatch_semaphore_create(0);
    __block BOOL may = NO;
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
                             completionHandler:^(BOOL granted) {
                               may = granted;
                               dispatch_semaphore_signal(answered);
                             }];
    if (dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_SEC)) != 0) {
      std::printf("no answer to the question about the microphone\n");
      return 3;
    }
    std::printf("permission: %s\n", may ? "given" : "refused");
    if (!may) return 2;

    Heard h;
    AudioDeviceIOProcID proc = nullptr;
    std::string why;
    AudioObjectID mic = kAudioObjectUnknown;
    for (int i = 0; i < 100 && mic == kAudioObjectUnknown; ++i) {  // until somebody feeds it
      mic = StartOurs(Device::kMicrophone, Record, &h, &proc, &why);
      if (mic == kAudioObjectUnknown) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (mic == kAudioObjectUnknown) {
      std::printf("the microphone: %s\n", why.c_str());
      return 1;
    }
    std::printf("recording\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(seconds * 1000)));
    StopOurs(mic, proc);
    std::printf("%llu samples right and in their place, %llu wrong, %llu silent (%llu of them after the sound had begun)\n",
                static_cast<unsigned long long>(h.right), static_cast<unsigned long long>(h.wrong),
                static_cast<unsigned long long>(h.silent), static_cast<unsigned long long>(h.silent_after));
    return h.right > 0 && h.wrong == 0 ? 0 : 1;
  }
}
