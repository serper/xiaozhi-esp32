"""Compile production asynchronous ingest, worker and reset methods with a held AFE."""
import shutil,subprocess,tempfile,unittest
from pathlib import Path
from test_audio_output_cancel import method
ROOT=Path(__file__).resolve().parents[2]
@unittest.skipUnless(shutil.which('c++'),'requires native C++')
class AfeAsyncTests(unittest.TestCase):
    def test_capture_while_backend_held_and_cancellation_reset_race(self):
        source=(ROOT/'main/audio/engines/afe_audio_engine.cc').read_text()
        signatures=['void AfeAudioEngine::Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata)', 'void AfeAudioEngine::ResetInputSession()', 'bool AfeAudioEngine::IngressCurrent(uint32_t generation)', 'AudioIngressDiagnostics AfeAudioEngine::GetInputDiagnostics()', 'void AfeAudioEngine::IngressTask()', 'void AfeAudioEngine::ApplyPendingReset()', 'void AfeAudioEngine::ProcessingTask()']
        driver=(ROOT/'scripts/tests/fixtures/afe_async_driver.cc').read_text().replace('// @METHODS@','\n'.join(method(source,s) for s in signatures))
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'test.cc').write_text(driver)
            subprocess.run(['c++','-std=c++23','-Wall','-Wextra','-Werror','-pthread','-fsanitize=undefined','-fno-sanitize-recover=undefined','-DCONFIG_SPUC_ASYNC_CAPTURE=1','-I',str(ROOT/'main'),str(p/'test.cc'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True,timeout=10)
