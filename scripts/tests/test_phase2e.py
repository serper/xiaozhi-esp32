"""Isolation matrix and production Opus head-of-line blocking, not an ESP32 CPU emulator."""
import json
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_audio_output_cancel import method
ROOT=Path(__file__).resolve().parents[2]
class IsolationTests(unittest.TestCase):
    def test_experiment_flags_are_orthogonal(self):
        builds=json.loads((ROOT/'main/boards/custom/spuc-s3-n16r8-dualmic-st7789/config.json').read_text())['builds']
        def options(suffix):
            b=next(b for b in builds if b['name'].endswith(suffix))
            return dict(x.split('=',1) for x in b['sdkconfig_append'])
        a,b,d=map(options,('-2e-a-fetchgate','-2e-b-trace','-2d'))
        self.assertEqual(a['CONFIG_SPUC_AFE_FETCH_GATE'],'y');self.assertEqual(a['CONFIG_SPUC_TX_TRACE'],'n')
        self.assertEqual(b['CONFIG_SPUC_AFE_FETCH_GATE'],'n');self.assertEqual(b['CONFIG_SPUC_TX_TRACE'],'y')
        knobs={'CONFIG_SPUC_AFE_FETCH_GATE','CONFIG_SPUC_TX_TRACE'}
        self.assertEqual({k:v for k,v in a.items() if k not in knobs},{k:v for k,v in d.items() if k not in knobs})
        self.assertEqual({k:v for k,v in b.items() if k not in knobs},{k:v for k,v in d.items() if k not in knobs})
    @unittest.skipUnless(shutil.which('c++'),'requires native C++')
    def test_real_opus_loop_cannot_decode_during_held_encoder(self):
        source=(ROOT/'main/audio/audio_service.cc').read_text()
        driver=(ROOT/'scripts/tests/fixtures/opus_competition_driver.cc').read_text().replace('// @METHODS@','\n'.join(method(source,s) for s in ['void AudioService::OpusCodecTask()','bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait)']))
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'test.cc').write_text(driver)
            for trace in (0,1):
                with self.subTest(trace=trace):
                    subprocess.run(['c++','-std=c++23','-Wall','-Wextra','-Werror','-pthread','-fsanitize=undefined','-fno-sanitize-recover=undefined',f'-DCONFIG_SPUC_TX_TRACE={trace}','-I',str(ROOT/'main'),str(p/'test.cc'),'-o',str(p/'test')],check=True)
                    subprocess.run([str(p/'test')],check=True,timeout=15)
