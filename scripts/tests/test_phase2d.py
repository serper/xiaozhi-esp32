"""Production gate/fetch ownership and bounded stream event recorder."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_audio_output_cancel import method
ROOT=Path(__file__).resolve().parents[2]
@unittest.skipUnless(shutil.which('c++'),'requires native C++')
class Phase2dTests(unittest.TestCase):
    def run_cpp(self, source, *flags):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'test.cc').write_text(source)
            subprocess.run(['c++','-std=c++23','-Wall','-Wextra','-Werror','-pthread','-fsanitize=undefined','-fno-sanitize-recover=undefined',*flags,'-I',str(ROOT/'main'),str(p/'test.cc'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True,timeout=15)
    def test_production_fetch_and_reset_with_notifications(self):
        source=(ROOT/'main/audio/engines/afe_audio_engine.cc').read_text()
        signatures=['void AfeAudioEngine::Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata)', 'void AfeAudioEngine::ResetInputSession()', 'bool AfeAudioEngine::IngressCurrent(uint32_t generation)', 'AudioIngressDiagnostics AfeAudioEngine::GetInputDiagnostics()', 'void AfeAudioEngine::IngressTask()', 'void AfeAudioEngine::ApplyPendingReset()', 'void AfeAudioEngine::ProcessingTask()']
        driver=(ROOT/'scripts/tests/fixtures/afe_async_driver.cc').read_text()
        driver=driver.replace('#include "audio/mmr_ingress.h"','#include "audio/mmr_ingress.h"\n#include "audio/afe_fetch_gate.h"')
        driver=driver.replace('assert(timeout == 2);','assert(timeout == 10);')
        driver=driver.replace('int event_group_ = 0, ingress_task_ = 1;','int event_group_ = 0, ingress_task_ = 1, processing_task_=2;\n audio_ingress::FetchGate fetch_gate_; std::atomic<bool> processing_exited_{false};')
        driver=driver.replace('        fetch_loops = 0;','        f.fetch_gate_.Begin(160,160); f.fetch_gate_.End();\n        fetch_loops = 0;')
        driver=driver.replace('    during_fetch = {};','''    during_fetch = {};
    // Empty gate must wait without calling vendor fetch; wake after a real feed.
    AfeAudioEngine empty; fetch_loops=0;
    int actual_fetches=0; during_fetch=[&]{++actual_fetches;};
    try {empty.ProcessingTask();}catch(const StopFetch&){}
    assert(actual_fetches==0);
    empty.fetch_gate_.Begin(160,160);empty.fetch_gate_.End();fetch_loops=0;
    try {empty.ProcessingTask();}catch(const StopFetch&){}
    assert(actual_fetches==1);
    // Reset cannot discard the need to drain a concurrently blocked feed.
    empty.fetch_gate_.Begin(160,160);empty.fetch_gate_.Reset();
    assert(empty.fetch_gate_.Take()); empty.fetch_gate_.End();assert(!empty.fetch_gate_.Take());
    // Graceful task parking only after ingress acknowledged termination.
    empty.ingress_stop_=true;empty.ingress_exited_=true;empty.ProcessingTask();
    assert(empty.processing_exited_);
    AfeAudioEngine partial;partial.ingress_stop_=true;partial.ingress_task_=0;
    partial.ProcessingTask();assert(partial.processing_exited_);

''')
        driver=driver.replace('// @METHODS@','\n'.join(method(source,s) for s in signatures))
        self.run_cpp(driver,'-DCONFIG_SPUC_ASYNC_CAPTURE=1','-DCONFIG_SPUC_AFE_FETCH_GATE=1')
    def test_real_feed_fetch_concurrency_slow_feed_and_inflight_reset(self):
        source=(ROOT/'main/audio/engines/afe_audio_engine.cc').read_text()
        driver=(ROOT/'scripts/tests/fixtures/afe_async_driver.cc').read_text()
        driver=driver[:driver.index('int main()')]
        driver=driver.replace('#include "audio/mmr_ingress.h"','#include "audio/mmr_ingress.h"\n#include "audio/afe_fetch_gate.h"')
        driver=driver.replace('static unsigned xEventGroupGetBits(int) { return 1 | 2; }','static std::atomic<unsigned> bits{3}; static unsigned xEventGroupGetBits(int){return bits;}')
        start=driver.index('static void xEventGroupWaitBits(');end=driver.index('constexpr int pdFALSE',start)
        driver=driver[:start]+'static void xEventGroupWaitBits(int,unsigned,int,int,int){}\n'+driver[end:]
        start=driver.index('static void xTaskNotifyGive(');end=driver.index('static void vTaskDelay',start)
        driver=driver[:start]+r"""
static std::mutex notify_mutex;static std::condition_variable notify_cv;static unsigned notifications=0;
static void xTaskNotifyGive(int){std::lock_guard l(notify_mutex);++notifications;notify_cv.notify_all();}
static void ulTaskNotifyTake(int,int ticks){std::unique_lock l(notify_mutex);notify_cv.wait_for(l,std::chrono::milliseconds(ticks*10),[]{return notifications>0;});notifications=0;}
static std::mutex vendor_mutex;static std::condition_variable vendor_cv;
static bool available=false;static std::atomic<bool> feeding{false};static std::atomic<int> fetch_calls{0};static int delay_ms=70;
"""+driver[end:]
        start=driver.index('struct FakeAfe {');end=driver.index('class AfeAudioEngine',start)
        driver=driver[:start]+r"""
struct FakeAfe{
 int resets=0;
 int get_feed_chunksize(void*){return 160;}int get_fetch_chunksize(void*){return 160;}
 void reset_buffer(void*){assert(!feeding);std::lock_guard l(vendor_mutex);available=false;++resets;}
 void feed(void*,const int16_t* pcm){
  for(int i=0;i<160;++i)assert(pcm[3*i]==1 && pcm[3*i+1]==-1 && pcm[3*i+2]==1001);
  feeding=true;std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
  {std::lock_guard l(vendor_mutex);available=true;}vendor_cv.notify_all();
  // Model feed backpressure: completion requires fetch to drain the vendor ring.
  std::unique_lock l(vendor_mutex);assert(vendor_cv.wait_for(l,500ms,[]{return !available;}));feeding=false;
 }
 Result* fetch_with_delay(void*,int ticks){assert(ticks==10);++fetch_calls;std::unique_lock l(vendor_mutex);
  static Result result;result.ret_value=vendor_cv.wait_for(l,100ms,[]{return available;})?0:ESP_FAIL;
  if(available){available=false;vendor_cv.notify_all();}return &result;
 }
}afe;
struct Codec{int input_channels(){return 3;}}codec;
"""+driver[end:]
        driver=driver.replace('int event_group_ = 0, ingress_task_ = 1;','int event_group_ = 0, ingress_task_ = 1, processing_task_=2; audio_ingress::FetchGate fetch_gate_;std::atomic<bool> processing_exited_{false};Codec* codec_=&codec;void OutputRawAudio(const std::vector<int16_t>&){}')
        driver=driver.replace('void* afe_data_ = nullptr;','void* afe_data_ = &afe;')
        old=method(driver,'void FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation)')
        driver=driver.replace(old,'void FeedSynchronous(std::vector<int16_t>&&,uint32_t);')
        signatures=['void AfeAudioEngine::Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata)', 'void AfeAudioEngine::ResetInputSession()', 'bool AfeAudioEngine::IngressCurrent(uint32_t generation)', 'AudioIngressDiagnostics AfeAudioEngine::GetInputDiagnostics()', 'void AfeAudioEngine::IngressTask()', 'void AfeAudioEngine::ApplyPendingReset()', 'void AfeAudioEngine::ProcessingTask()', 'void AfeAudioEngine::FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation)']
        driver=driver.replace('// @METHODS@','\n'.join(method(source,s) for s in signatures))
        driver+=r"""
int main(){
 for(int pause:{70,125})for(bool cancel:{false,true}){
  AfeAudioEngine e;bits=3;available=false;feeding=false;fetch_calls=0;delay_ms=pause;now_us=10000;
  std::thread fetch([&]{e.ProcessingTask();});
  std::this_thread::sleep_for(30ms);assert(fetch_calls==0); // no idle vendor polling
  std::thread ingress([&]{e.IngressTask();});auto data=Pcm(1);e.Feed(std::move(data),{10000,1,true});
  Wait([]{return feeding.load();});
  if(cancel){bits=0;e.ResetInputSession();e.ApplyPendingReset();assert(e.reset_pending_);}
  Wait([]{return !feeding.load();});
  if(cancel)Wait([&]{return !e.reset_pending_.load();});
  e.ingress_stop_=true;xTaskNotifyGive(1);ingress.join();xTaskNotifyGive(2);fetch.join();
  assert(e.ingress_exited_ && e.processing_exited_ && fetch_calls>0);
  assert(e.GetInputDiagnostics().dropped==0 && e.GetInputDiagnostics().discontinuities==0);
  if(cancel)assert(e.voice_results==0);
 }
}
"""
        # Constants used only by legacy, non-gated branches in the shared fixture.
        self.run_cpp(driver,'-DCONFIG_SPUC_ASYNC_CAPTURE=1','-DCONFIG_SPUC_AFE_FETCH_GATE=1','-Wno-unused-variable')
    def test_gate_bounded_and_trace_first_pcm_generation_and_recovery(self):
        self.run_cpp(r'''
#include "audio/afe_fetch_gate.h"
#include "audio/stream_trace_model.h"
#include <cassert>
#include <thread>
#include <mutex>
int main(){
 audio_ingress::FetchGate gate;assert(!gate.Take());
 for(int i=0;i<100;++i){gate.Begin(160,160);gate.End();}
 int credits=0;while(gate.Take())++credits;assert(credits==4);
 gate.Begin(160,320);gate.End();assert(gate.Take());assert(!gate.Take());
 using namespace stream_trace;Model m;
 m.SetState(3,1);m.SetGeneration(1,2);m.Record(Receive,100,50,0);
 m.Record(Output,1000,480,1);assert(m.stats[FirstPcm].n==1 && m.stats[FirstPcm].maximum==900);
 m.Record(Write,1100,100,640);m.Record(Write,31100,200,640);
 assert(m.stats[WriteInterval].maximum==30000);
 m.Busy(false);m.Dma(true,32000);m.Busy(true);m.Dma(true,33000);m.Dma(false,34000);
 assert(m.stats[DmaZeroIdle].n==1 && m.stats[DmaZeroBusy].n==1 && m.stats[DmaNonzero].n==1);
 m.Record(PcmPop,35000,0,0);m.Record(PcmEnqueue,36000,1,0);
 assert(m.stats[PcmPop].minimum==0 && m.stats[PcmEnqueue].maximum==1);
 m.SetGeneration(2,40000);m.Record(Output,41000,480,2);assert(m.stats[FirstPcm].n==1);
 m.Record(Receive,42000,50,0);m.Record(Output,43000,480,2);assert(m.stats[FirstPcm].n==2);
 std::mutex lock;std::thread a([&]{for(int i=0;i<10000;++i){std::lock_guard l(lock);m.Record(Receive,44000+i,10,0);}});
 std::thread b([&]{for(int i=0;i<10000;++i){std::lock_guard l(lock);m.Record(RxDrop,44000+i,1,0);}});a.join();b.join();
 Event e;int n=0;while(m.Pop(e)){assert(e.generation==2);++n;}assert(n==128 && m.overwritten>0);
 assert(m.stats[RxDrop].n==10000);assert(m.stats[Receive].n==10002);
}
''')
