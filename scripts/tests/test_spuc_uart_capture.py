"""Offline serial double only; these tests never instantiate pySerial or a physical TTY."""
import importlib.util
import json
from pathlib import Path
import tempfile
import subprocess
import sys
import unittest
ROOT=Path(__file__).resolve().parents[2]
spec=importlib.util.spec_from_file_location('capture_owner',ROOT/'scripts/spuc_uart_capture.py')
module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
class CaptureTests(unittest.TestCase):
    def run_case(self, failure=False, boot=False, planned=False):
        with tempfile.TemporaryDirectory() as d:
            out=Path(d)/'capture';calls=[];now=[0]
            class Port:
                port='FAKE';dtr=False;rts=False;is_open=False
                def open(self):calls.append('open');self.is_open=True
                def fileno(self):return 77
                def close(self):calls.append('close');self.is_open=False
                def read(self,n):
                    calls.append('read');now[0]+=1
                    i=calls.count('read')
                    def command(name,value):
                        t=out/'control'/name;t.with_suffix('.tmp').write_text(json.dumps(value));t.with_suffix('.tmp').rename(t)
                    if failure and i==2:raise OSError('simulated disconnect')
                    if i==1:
                        command('00.json',{'action':'planned_reset'}) if planned else None
                        command('01.json',{'action':'stage','name':'idle'})
                        return b'ESP-ROM:test\n'
                    if i==2:
                        command('02.json',{'action':'rotate'});command('03.json',{'action':'arm'})
                        return b'waiting for human\n'
                    if i==3 and boot:return b'ESP-ROM:unexpected\n'
                    if i==4:command('04.json',{'action':'stop','reason':'audio_failure'})
                    return b'pcm\n'
            def factory(event):calls.append('factory');return Port()
            if failure:
                with self.assertRaises(OSError):module.capture(factory,out,100,lambda:now[0])
            else:module.capture(factory,out,100,lambda:now[0],reset=(lambda port:calls.append('planned_reset')) if planned else None)
            self.assertEqual(calls.count('planned_reset'),int(planned));
            self.assertEqual(calls.count('factory'),1);self.assertEqual(calls.count('open'),1);self.assertEqual(calls.count('close'),1)
            events=[json.loads(l) for l in (out/'events.jsonl').read_text().splitlines()]
            self.assertEqual([e['fd'] for e in events if e['event'] in ('opened','close_attempt')],[77,77])
            summary=json.loads((out/'summary.json').read_text())
            self.assertEqual(summary['reason'],'reader_error' if failure else 'boot_during_window' if boot else 'audio_failure')
            self.assertFalse(summary['electrical_reset_safety_validated'])
            if not failure:
                self.assertEqual(summary['segments'],2)
                self.assertEqual(b''.join(f.read_bytes() for f in sorted(out.glob('*.raw'))), b'ESP-ROM:test\nwaiting for human\n'+(b'ESP-ROM:unexpected\n' if boot else b'pcm\npcm\n'))
    def test_rotation_stage_human_wait_one_descriptor(self):self.run_case()
    def test_disconnect_closes_once_without_reconnect(self):self.run_case(failure=True)
    def test_unexpected_boot_stops_window(self):self.run_case(boot=True)

    def test_cli_requires_explicit_port_authorization_before_creation(self):
        with tempfile.TemporaryDirectory() as d:
            out=Path(d)/'never-created'
            r=subprocess.run([sys.executable,'-B',str(ROOT/'scripts/spuc_uart_capture.py'),'--output',str(out)],capture_output=True,text=True)
            self.assertEqual(r.returncode,2);self.assertFalse(out.exists())

    def test_approved_reset_reuses_same_descriptor_before_arm(self):self.run_case(planned=True)
