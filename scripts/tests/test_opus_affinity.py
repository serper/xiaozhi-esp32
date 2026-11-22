"""Bounded single-producer probe, including nested immutable handoff and real adapter."""
from pathlib import Path
import json, shutil, subprocess, tempfile, unittest
ROOT=Path(__file__).resolve().parents[2]

@unittest.skipUnless(shutil.which('c++'), 'requires native C++')
class AffinityTests(unittest.TestCase):
    def run_cpp(self, source, adapter=False):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)
            if adapter:
                (p/'freertos').mkdir()
                (p/'esp_attr.h').write_text('#define DRAM_ATTR\n')
                (p/'esp_log.h').write_text('#define ESP_LOGI(...) (++logs)\n')
                (p/'esp_timer.h').write_text('inline long long tick=0;inline long long esp_timer_get_time(){return ++tick;}\n')
                (p/'freertos/FreeRTOS.h').write_text('')
                (p/'freertos/task.h').write_text('inline int affinity=2147483647;inline int xTaskGetCoreID(void*){return affinity;}inline int xPortGetCoreID(){return 0;}\n')
                source='inline int logs=0;\n#include "audio/opus_affinity_probe.cc"\n'+source
            (p/'test.cc').write_text(source)
            subprocess.run(['c++','-std=c++23','-Wall','-Wextra','-Werror','-Wno-unused-variable','-pthread',
                            '-fsanitize=undefined','-fno-sanitize-recover=undefined',
                            '-DCONFIG_SPUC_OPUS_AFFINITY_PROBE=1', '-I',str(p),'-I',str(ROOT/'main'),str(p/'test.cc'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True,timeout=20)

    def test_nested_change_waits_for_all_scopes_before_handoff(self):
        self.run_cpp(r'''
#include "audio/opus_affinity_model.h"
#include <cassert>
using namespace opus_affinity;
int main(){Model m;m.Context(true,false);assert(m.Eligible(Operation::DecoderSetup));
 auto a=m.Begin(Operation::DecoderSetup,24000,16000,{10,INT32_MAX,0});
 assert(m.Eligible(Operation::RateOpen));auto b=m.Begin(Operation::RateOpen,24000,16000,{12,INT32_MAX,0});
 m.End(b,{20,0,0});assert(!m.Ready());assert(!m.Eligible(Operation::Encode));
 m.End(a,{25,0,0});assert(m.Ready() && m.Size()==2 && m.Reason()==1);
 assert(m.Records()[b].flags&8);assert(m.Records()[a].wall_us==15);
}
''')

    def test_boot_quota_cannot_exhaust_voice_and_real_core_migration_is_not_pin(self):
        self.run_cpp(r'''
#include "audio/opus_affinity_model.h"
#include <cassert>
using namespace opus_affinity;
int main(){Model m;
 for(int i=0;i<1000;++i)if(m.Eligible(Operation::Decode)){
 auto t=m.Begin(Operation::Decode,16000,16000,{i*2,INT32_MAX,0});m.End(t,{i*2+1,INT32_MAX,1});}
 assert(m.Size()==8 && !m.Ready());m.Context(true,false);
 assert(m.Eligible(Operation::Decode));auto t=m.Begin(Operation::Decode,24000,16000,{3000,INT32_MAX,1});
 m.End(t,{3001,INT32_MAX,0});assert(m.Size()==9 && !m.Ready());assert(m.Records()[t].flags&1);
 for(int i=0;i<1000;++i)if(m.Eligible(Operation::Encode)){
 auto k=m.Begin(Operation::Encode,16000,16000,{4000+i*2,INT32_MAX,0});m.End(k,{4001+i*2,INT32_MAX,0});}
 assert(m.Ready() && m.Reason()==2 && m.Size()<=Model::kCapacity);
}
''')

    def test_between_boundaries_is_distinguished_from_inside_call(self):
        self.run_cpp(r'''
#include "audio/opus_affinity_model.h"
#include <cassert>
using namespace opus_affinity;
int main(){Model m;assert(m.Eligible(Operation::Decode));auto a=m.Begin(Operation::Decode,16000,16000,{1,INT32_MAX,0});m.End(a,{2,INT32_MAX,0});
 assert(m.Eligible(Operation::Encode));auto b=m.Begin(Operation::Encode,16000,16000,{3,1,1});assert(!m.Ready());m.End(b,{4,1,1});
 assert(m.Ready());assert((m.Records()[b].flags&16) && !(m.Records()[b].flags&8));}
''')

    def test_adapter_one_shot_publication_and_no_snapshots_after_freeze(self):
        self.run_cpp(r'''
#include <cassert>
#include <thread>
using namespace opus_affinity;
int main(){SetContext(true,false);{
 Scope outer(Operation::DecoderSetup,24000,16000);{Scope inner(Operation::RateOpen,24000,16000);affinity=0;}
 std::thread reader([]{ReportIfSafe(true);ReportIfSafe(true);assert(logs==0);});reader.join();
 }
 auto captured=tick;{Scope disabled(Operation::Decode,24000,16000);}assert(tick==captured);
 ReportIfSafe(false);ReportIfSafe(true);assert(logs==0);ReportIfSafe(true);assert(logs==3);
 for(int i=0;i<100;++i){ReportIfSafe(true);}
 assert(logs==3);
}
''',adapter=True)

    def test_publication_is_bounded_pauses_for_activity_and_never_repeats(self):
        self.run_cpp(r'''
#include <cassert>
using namespace opus_affinity;
int main(){SetContext(true,false);
 for(int n=0;n<200;++n){Scope a(Operation::Decode,24000,24000);Scope b(Operation::Encode,16000,16000);}
 assert(ReportPending());ReportIfSafe(true);assert(logs==0);ReportIfSafe(true);assert(logs==5);
 ReportIfSafe(false);ReportIfSafe(true);assert(logs==5);
 for(int n=0;n<100 && ReportPending();++n){auto old=logs;ReportIfSafe(true);assert(logs-old<=4);}
 assert(!ReportPending() && logs==17);auto old=logs;ReportIfSafe(true);assert(logs==old);
}
''',adapter=True)

class IsolationTests(unittest.TestCase):
    def test_variant_is_b_plus_only_probe(self):
        builds=json.loads((ROOT/'main/boards/custom/spuc-s3-n16r8-dualmic-st7789/config.json').read_text())['builds']
        def cfg(suffix):return dict(v.split('=',1) for v in next(b for b in builds if b['name'].endswith(suffix))['sdkconfig_append'])
        b,g=cfg('-2e-b-trace'),cfg('-go-affinity')
        self.assertEqual({k:v for k,v in g.items() if k not in ('CONFIG_SPUC_OPUS_AFFINITY_PROBE','CONFIG_SPUC_SCHED_DIAGNOSTICS')},b)
        self.assertEqual(g['CONFIG_SPUC_AFE_FETCH_GATE'],'n');self.assertEqual(g['CONFIG_SPUC_TX_TRACE'],'y')
        self.assertEqual(g['CONFIG_SPUC_SCHED_DIAGNOSTICS'],'n');self.assertEqual(g['CONFIG_SPUC_OPUS_AFFINITY_PROBE'],'y')
