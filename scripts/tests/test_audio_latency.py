"""Production latency accounting, scopes and state tags with a virtual clock."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

@unittest.skipUnless(shutil.which('c++'), 'requires native C++')
class LatencyTests(unittest.TestCase):
    def test_scopes_and_window_reset(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)
            (p/'freertos').mkdir()
            (p/'freertos/FreeRTOS.h').write_text('''#pragma once
#include <mutex>
using portMUX_TYPE=std::mutex;
#define portMUX_INITIALIZER_UNLOCKED {}
#define portENTER_CRITICAL(p) (p)->lock()
#define portEXIT_CRITICAL(p) (p)->unlock()
#define portENTER_CRITICAL_ISR(p) (p)->lock()
#define portEXIT_CRITICAL_ISR(p) (p)->unlock()
''')
            (p/'esp_timer.h').write_text('#pragma once\n#include <cstdint>\ninline int64_t now=0;\ninline int64_t esp_timer_get_time(){return now;}\n')
            (p/'test.cc').write_text('''#include "audio/latency_trace.h"
#include <cassert>
int main(){
 using namespace audio_trace;
 State(5);
 {Span span(AfeFeed); now+=404859; State(6);}
 assert(stats[1][AfeFeed].maximum==404859 && stats[2][AfeFeed].count==0);
 assert(stats[1][AfeFeed].over10ms==1 && stats[1][AfeFeed].over40ms==1);
 Stat copy=stats[1][AfeFeed];stats[1][AfeFeed]={};
 assert(copy.sum==404859 && stats[1][AfeFeed].count==0);
 Dma(true);Busy(true);Dma(true);Dma(false);Busy(false);
 assert(stats[2][DmaZeroIdle].count==1 && stats[2][DmaZeroBusy].count==1 && stats[2][DmaNonzero].count==1);
 Stat s; s.Add(10);s.Add(40001);assert(s.sum==40011 && s.count==2 && s.maximum==40001);
 State(999);assert(State()==13);
}
''')
            subprocess.run(['c++','-std=c++23','-Wall','-Wextra','-Werror','-fsanitize=undefined','-DCONFIG_SPUC_LATENCY_DIAGNOSTICS=1','-I',str(p),'-I',str(ROOT/'main'),str(p/'test.cc'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True)
