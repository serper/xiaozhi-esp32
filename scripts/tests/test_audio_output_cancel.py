"""Run production AudioOutputTask/ResetDecoder with a controlled concurrent codec."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def method(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class AudioOutputCancellationTest(unittest.TestCase):
    def test_reset_invalidates_popped_and_inflight_audio_and_flushes_while_idle(self):
        source = (ROOT / "main/audio/audio_service.cc").read_text()
        methods = "\n".join(method(source, signature) for signature in (
            "void AudioService::AudioOutputTask()",
            "void AudioService::ResetDecoder()",
        ))
        start = source.index("                // Keep the first microphone")
        end = source.index("                PushTaskToEncodeQueue", start)
        extraction = source[start:end]
        driver = r"""
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#define CONFIG_USE_SERVER_AEC 0
#define ESP_LOGW(...) ((void)0)
using namespace std::chrono_literals;
inline void esp_timer_stop(void*) {}
inline void esp_timer_start_periodic(void*,int) {}
inline void esp_opus_dec_reset(void*) {}
constexpr int AUDIO_POWER_CHECK_INTERVAL_MS=1000;
struct Codec {
 int channels=1;
 int input_channels()const{return channels;}
 std::atomic<uint32_t> generation{0};
 std::atomic<int> entered{0},sent{0},flushed{0};
 std::mutex mutex;
 std::condition_variable cv;
 bool release=false;
 bool output_enabled()const{return true;}
 void EnableOutput(bool){}
 void CancelOutput(uint32_t g){generation.store(g);}
 void FlushOutput(){++flushed;}
 void OutputData(std::vector<int16_t>&,uint32_t expected){
  ++entered;
  std::unique_lock lock(mutex);
  cv.wait(lock,[&]{return release;});
  if(expected==generation.load())++sent;
 }
} codec;
void ExtractFirstMicrophone(std::vector<int16_t>& data,Codec* codec_){
// @EXTRACTION@
}
struct Task {std::vector<int16_t> pcm{123};uint32_t playback_id=1,media_position_ms=0;};
struct Queue:std::deque<Task>{void pop_front(){std::deque<Task>::pop_front();}};
struct Callbacks {std::function<void(uint32_t,uint32_t)> on_playback_progress;
 std::function<void()> on_playback_drained;};
class AudioService {
public:
 Codec* codec_=&codec;
 std::mutex audio_queue_mutex_,decoder_mutex_;
 std::condition_variable audio_queue_cv_;
 Queue audio_playback_queue_,audio_decode_queue_,audio_testing_queue_,timestamp_queue_;
 std::atomic<bool> service_stopped_{false};
 uint32_t playback_generation_=0;
 bool output_in_flight_=false;
 void* audio_power_timer_=nullptr;
 void* opus_decoder_=nullptr;
 std::chrono::steady_clock::time_point last_output_time_;
 struct {int playback_count=0;} debug_statistics_;
 Callbacks callbacks_;
 bool MarkPlaybackDrainedLocked(){return false;}
 void AudioOutputTask();
 void ResetDecoder();
};
// @METHODS@
static void wait_for(const std::function<bool()>& predicate){
 auto deadline=std::chrono::steady_clock::now()+2s;
 while(!predicate() && std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
 assert(predicate());
}
int main(){
 for(int channels:{1,2,3}){
  codec.channels=channels;std::vector<int16_t> data;
  for(int frame=0;frame<4;++frame)for(int ch=0;ch<channels;++ch)data.push_back(frame+100*ch);
  ExtractFirstMicrophone(data,&codec);assert(data.size()==4);
  for(int frame=0;frame<4;++frame)assert(data[frame]==frame);
 }
 AudioService service;
 // Cancel after pop, in the progress callback, before entering the codec.
 service.callbacks_.on_playback_progress=[&](uint32_t,uint32_t){service.ResetDecoder();};
 service.audio_playback_queue_.push_back(Task{});
 std::thread worker([&]{service.AudioOutputTask();});
 wait_for([&]{return codec.entered.load()==1;});
 {std::lock_guard lock(codec.mutex);codec.release=true;codec.cv.notify_all();}
 wait_for([&]{return codec.flushed.load()==1;});
 assert(codec.sent.load()==0);
 // Reset while idle must still wake the worker to flush DMA/history.
 service.ResetDecoder();
 wait_for([&]{return codec.flushed.load()==2;});
 // Cancellation inside an in-flight write also invalidates its generation.
 service.callbacks_.on_playback_progress=nullptr;
 {std::lock_guard lock(codec.mutex);codec.release=false;}
 {std::lock_guard lock(service.audio_queue_mutex_);
  service.audio_playback_queue_.push_back(Task{});service.audio_queue_cv_.notify_all();}
 wait_for([&]{return codec.entered.load()==2;});
 service.ResetDecoder();
 {std::lock_guard lock(codec.mutex);codec.release=true;codec.cv.notify_all();}
 wait_for([&]{return codec.flushed.load()==3;});
 assert(codec.sent.load()==0);
 {std::lock_guard lock(service.audio_queue_mutex_);
  service.service_stopped_.store(true);service.audio_queue_cv_.notify_all();}
 worker.join();assert(codec.flushed.load()==4);
}
""".replace("// @METHODS@", methods).replace("// @EXTRACTION@", extraction)
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory) / "output.cc"
            binary = Path(directory) / "output"
            cpp.write_text(driver)
            subprocess.run([
                "c++", "-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread",
                "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                str(cpp), "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)
