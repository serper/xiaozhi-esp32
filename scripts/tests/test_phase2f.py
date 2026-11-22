"""Real bounded recorder/accounting models and instrumented production Opus scheduling."""
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_audio_output_cancel import method

ROOT = Path(__file__).resolve().parents[2]

@unittest.skipUnless(shutil.which('c++'), 'requires native C++')
class SchedulingTests(unittest.TestCase):
    def compile_run(self, source):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)
            (p/'test.cc').write_text(source)
            subprocess.run(['c++', '-std=c++23', '-Wall', '-Wextra', '-Werror', '-pthread',
                            '-fsanitize=undefined', '-fno-sanitize-recover=undefined',
                            '-I', str(ROOT/'main'), str(p/'test.cc'), '-o', str(p/'test')], check=True)
            subprocess.run([str(p/'test')], check=True, timeout=20)

    def test_ring_preserves_before_after_trigger_and_stays_bounded(self):
        self.compile_run(r'''
#include "audio/scheduling_model.h"
#include <cassert>
#include <iostream>
using namespace scheduling_trace;
int main() {
 FlightRecorder mmr, tx;
 for (int n=0;n<1000;++n) { Event e; e.us=n; e.seq=n; e.eof_us=5000000000LL+n; mmr.Record(e); tx.Record(e); }
 mmr.Trigger(1000,1);
 for(int n=1000;n<1096;++n){Event e;e.us=n;e.seq=n;mmr.Record(e);tx.Record(e);}
 assert(mmr.Frozen() && !tx.Frozen());
 Event e; assert(mmr.Pop(e)); assert(e.seq==712); assert(e.eof_us==5000000712LL);
 unsigned count=1;while(mmr.Pop(e))++count; assert(count==384 && e.seq==1095);
 mmr.Record({}); assert(mmr.omitted==1);mmr.Trigger(2000,1);assert(mmr.suppressed==1);
 tx.Trigger(2000,2);tx.Poll(501999);assert(!tx.Frozen());tx.Poll(502000);assert(tx.Frozen());
 std::cout << "Event=" << sizeof(Event) << " Recorder=" << sizeof(FlightRecorder) << " Scheduler=" << sizeof(Scheduler) << '\n';
}
''')

    def test_scheduled_time_excludes_descheduling_and_handles_migration(self):
        self.compile_run(r'''
#include "audio/scheduling_model.h"
#include <cassert>
using namespace scheduling_trace;
int main(){
 Scheduler s; int a=s.Register(1),b=s.Register(2);assert(a>=0 && b>=0);
 s.Switch(1,0,true,0);assert(s.Cpu(1,1000)==1000);
 s.Switch(1,0,false,1000);s.Ready(1,1000);
 s.Switch(2,0,true,1000);s.Switch(2,0,false,71000);
 s.Switch(1,1,true,71800);assert(s.Cpu(1,72800)==2000); assert(s.CoreCpu(1,0,72800)==1000 && s.CoreCpu(1,1,72800)==1000);
 assert(s.tasks[a].ready_max==70800 && s.tasks[a].runs==2);
 s.Switch(1,1,false,72800);assert(s.Cpu(1,300000)==2000);
 assert(s.Cpu(2,300000)==70000);assert(s.Cpu(999,300000)==0);
 auto epoch=s.tasks[a].epoch;s.Remove(1);assert(s.Find(1)<0);assert(s.Register(1)==a);
 assert(s.tasks[a].epoch==epoch+1 && s.Cpu(1,300000)==0);
 for(unsigned i=3;i<=33;++i){s.Register(i);} assert(s.registry_full==1);
 Stat stat;stat.Add(300000,2000);assert(stat.wall==300000 && stat.cpu==2000);
}
''')

    def test_saturation_trigger_uses_real_mmr_policy_and_recovers(self):
        self.compile_run(r'''
#define CONFIG_SPUC_SCHED_DIAGNOSTICS 1
#include "audio/mmr_ingress.h"
#include "audio/scheduling_model.h"
#include <cassert>
#include <mutex>
#include <thread>
using namespace scheduling_trace;
int main(){
 audio_ingress::Queue q;FlightRecorder r;std::mutex lock;int16_t pcm[480]{};
 std::thread producer([&]{for(unsigned n=1;n<=30;++n){std::lock_guard l(lock);auto before=q.Snapshot();
 q.Push(pcm,480,{n*10000LL,n,true},n*10000LL);auto after=q.Snapshot();Event e;e.seq=n;e.input_generation=q.Generation();r.Record(e);
 if(after.dropped!=before.dropped){r.Trigger(n*10000LL,1);} assert(q.Snapshot().depth<=12);}});
 producer.join();assert(q.Snapshot().dropped==18);assert(q.last_dropped.sequence==18);assert(r.trigger_us==130000);
 audio_ingress::Queue::Block b;assert(q.Pop(b,300000));assert(b.metadata.sequence==19);
 auto old=b.generation;q.Reset(300001);assert(!q.Fresh(b,300002));assert(q.Generation()!=old);
 assert(q.Push(pcm,480,{310000,31,true},310000));assert(q.Pop(b,310000));assert(b.metadata.sequence==31);
}
''')

    def test_production_opus_with_new_spans_keeps_bounded_queues_and_cancellation(self):
        source = (ROOT/'main/audio/audio_service.cc').read_text()
        driver = (ROOT/'scripts/tests/fixtures/opus_competition_driver.cc').read_text()
        # Compile real instrumented methods against a deterministic backend, not ESP-SR.
        shim = r'''
#include "audio/scheduling_model.h"
static int64_t esp_timer_get_time(){return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
namespace scheduling_trace {
static std::mutex m;static Stat encode,decode;
static uint64_t cpu(){timespec t;clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);return t.tv_sec*1000000ULL+t.tv_nsec/1000;}
static uint64_t Cpu(){return cpu();}
static void Record(Kind,uint32_t=0,uint32_t=0,uint32_t=0,uint32_t=0,uint32_t=0,int64_t=0){}
static void PacketQueued(const void*,uint32_t,int64_t){}
static void PacketDecode(const void*,uint32_t){}
struct Span{Kind k;int64_t start=esp_timer_get_time();uint64_t used=cpu();bool ended=false;explicit Span(Kind kind):k(kind){}~Span(){End();}void End(){if(ended)return;ended=true;std::lock_guard l(m);if(k==Encode)encode.Add(esp_timer_get_time()-start,cpu()-used);if(k==Decode)decode.Add(esp_timer_get_time()-start,cpu()-used);}};
}
'''
        driver = driver.replace('#define ESP_LOGW', shim+'\n#define ESP_LOGW', 1)
        driver = driver.replace('// @METHODS@', '\n'.join(method(source, s) for s in [
            'void AudioService::OpusCodecTask()',
            'bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait)']))
        driver = '#define CONFIG_SPUC_SCHED_DIAGNOSTICS 1\n'+driver
        # Existing fixture proves decode remains queued while encode is held, then recovers.
        driver = driver.replace('codec.join();', 'codec.join();')
        self.compile_run(driver)

    def test_instrumented_ingress_reset_and_shutdown_with_held_afe(self):
        source=(ROOT/'main/audio/engines/afe_audio_engine.cc').read_text()
        signatures=['void AfeAudioEngine::Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata)',
                    'void AfeAudioEngine::ResetInputSession()',
                    'bool AfeAudioEngine::IngressCurrent(uint32_t generation)',
                    'AudioIngressDiagnostics AfeAudioEngine::GetInputDiagnostics()',
                    'void AfeAudioEngine::IngressTask()', 'void AfeAudioEngine::ApplyPendingReset()',
                    'void AfeAudioEngine::ProcessingTask()']
        driver=(ROOT/'scripts/tests/fixtures/afe_async_driver.cc').read_text()
        shim=r'''
#include "audio/scheduling_model.h"
namespace scheduling_trace {
static FlightRecorder recorder;static std::mutex profiler_lock;
static void Record(Kind k,uint32_t a=0,uint32_t b=0,uint32_t c=0,uint32_t seq=0,uint32_t ig=0,int64_t eof=0){
 std::lock_guard l(profiler_lock);Event e;e.kind=k;e.us=esp_timer_get_time();e.a=a;e.b=b;e.c=c;e.seq=seq;e.input_generation=ig;e.eof_us=eof;recorder.Record(e);}
static void Trigger(unsigned reason){std::lock_guard l(profiler_lock);recorder.Trigger(esp_timer_get_time(),reason);}
static void Context(uint32_t,uint32_t,int64_t){}
struct Span{Kind k;bool ended=false;explicit Span(Kind kind):k(kind){Record(k);}~Span(){End();}void End(){if(!ended){ended=true;Record(k,0,0,1);}}};
}
'''
        driver=driver.replace('// @METHODS@',shim+'\n'+'\n'.join(method(source,sig) for sig in signatures))
        driver='#define CONFIG_SPUC_SCHED_DIAGNOSTICS 1\n#define CONFIG_SPUC_ASYNC_CAPTURE 1\n'+driver
        self.compile_run(driver)

class ConfigurationTests(unittest.TestCase):
    def test_report_format_argument_counts(self):
        source=(ROOT/'main/boards/custom/spuc-s3-n16r8-dualmic-st7789/scheduling_report.cc').read_text()
        found=0
        for match in re.finditer(r'ESP_LOGI\(',source):
            args=[];start=match.end();depth=0;quoted=False;escaped=False
            for i in range(start,len(source)):
                char=source[i]
                if quoted:
                    if escaped: escaped=False
                    elif char=='\\': escaped=True
                    elif char=='"': quoted=False
                    continue
                if char=='"': quoted=True
                elif char=='(': depth+=1
                elif char==')':
                    if depth==0:
                        args.append(source[start:i]);break
                    depth-=1
                elif char==',' and depth==0:
                    args.append(source[start:i]);start=i+1
            fmt=''.join(re.findall(r'"([^"\\]*(?:\\.[^"\\]*)*)"',args[1]))
            fields=re.findall(r'%(?!%)[-+0-9. #]*[hlzjt]*[a-zA-Z]',fmt)
            self.assertEqual(len(args)-2,len(fields),fmt)
            found+=1
        self.assertGreaterEqual(found,6)

    def test_diagnostic_is_separate_and_does_not_change_audio_or_lcd_knobs(self):
        builds=json.loads((ROOT/'main/boards/custom/spuc-s3-n16r8-dualmic-st7789/config.json').read_text())['builds']
        f=next(x for x in builds if x['name'].endswith('-2f-scheduling'))
        options=dict(x.split('=',1) for x in f['sdkconfig_append'])
        self.assertEqual(options['CONFIG_SPUC_SCHED_DIAGNOSTICS'],'y')
        self.assertEqual(options['CONFIG_SPUC_AFE_FETCH_GATE'],'n')
        self.assertEqual(options['CONFIG_SPUC_TX_TRACE'],'n')
        self.assertEqual(options['CONFIG_SPUC_LCD_DIAGNOSTIC'],'n')
        normal=dict(x.split('=',1) for x in builds[0]['sdkconfig_append'])
        self.assertEqual(normal['CONFIG_SPUC_SCHED_DIAGNOSTICS'],'n')
