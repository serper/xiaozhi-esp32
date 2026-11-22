"""Host-only capture owner. Never flashes, reconnects, or calls reset.
Control: atomically rename JSON files into OUT/control: {"action":"stage","name":"voice"},
{"action":"rotate"}, {"action":"arm"}, or {"action":"stop"}.
Opening/closing a real UART can still affect control lines; electrical safety is unproven.
"""
import argparse
import codecs
import datetime
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import time

FATAL = re.compile(r'Guru Meditation|watchdog|task_wdt|Interrupt wdt|assert failed|CORRUPT HEAP|ESP_ERROR_CHECK failed', re.I)


def capture(factory, output, max_seconds=1200, clock=time.monotonic, reset=None):
    output = Path(output)
    output.mkdir(parents=True, exist_ok=False)
    output.chmod(0o700)
    control = output / 'control'
    control.mkdir()
    decoder = codecs.getincrementaldecoder('utf-8')('replace')
    port = None
    raw = decoded = None
    segment = 0
    stage = 'pre-window'
    boots = 0
    armed = False
    reset_done = False
    line_buffer = ''
    reason = 'time_limit'
    start = clock()
    events = (output / 'events.jsonl').open('x')

    def event(kind, **values):
        events.write(json.dumps({'utc': datetime.datetime.now(datetime.timezone.utc).isoformat(),
                                'host_monotonic': clock(), 'event': kind, **values}) + '\n')
        events.flush()

    def rotate():
        nonlocal raw, decoded, segment
        if raw:
            raw.close()
            decoded.close()
        segment += 1
        raw = (output / f'uart-{segment:03}.raw').open('xb')
        decoded = (output / f'uart-{segment:03}.log').open('x')
        event('file_segment', segment=segment)

    try:
        rotate()
        port = factory(event)  # Unopened serial object; no second factory call exists.
        event('open_attempt', port=port.port, dtr=port.dtr, rts=port.rts)
        port.open()
        event('opened', fd=port.fileno())
        while clock() - start < max_seconds:
            # read timeout is bounded; controls never replace the reader or its descriptor.
            data = port.read(4096)
            if data:
                offset = raw.tell()
                raw.write(data)
                raw.flush()
                text = decoder.decode(data)
                decoded.write(text)
                decoded.flush()
                event('rx', segment=segment, offset=offset, bytes=len(data), stage=stage)
                line_buffer += text
                lines = line_buffer.split('\n')
                line_buffer = lines.pop()
                fatal = False
                for line in lines:
                    if 'ESP-ROM:' in line:
                        boots += 1
                        event('boot_observed', count=boots, stage=stage)
                        if armed:
                            reason = 'boot_during_window'
                            fatal = True
                    if FATAL.search(line):
                        event('fatal_observed', line=line[:500], stage=stage)
                        reason = 'fatal_log'
                        fatal = True
                if len(line_buffer) > 16384:
                    event('oversized_line', chars=len(line_buffer))
                    line_buffer = line_buffer[-16384:]
                if fatal:
                    event('functional_stop', reason=reason)
                    break
            stop = False
            for request in sorted(control.glob('*.json')):
                value = {}
                try:
                    value = json.loads(request.read_text())
                    action = value['action']
                    if action == 'stage':
                        stage = str(value['name'])[:100]
                        event('stage', name=stage)
                    elif action == 'arm':
                        armed = True
                        event('window_start', boots_before=boots)
                    elif action == 'planned_reset':
                        if armed or reset_done or reset is None:
                            raise ValueError('Reset requires separate approval, before arm, once only')
                        reset_done = True
                        event('planned_reset_start')
                        reset(port)
                        event('planned_reset_end')
                    elif action == 'rotate':
                        rotate()
                    elif action == 'stop':
                        reason = str(value.get('reason', 'requested_stop'))[:100]
                        event('functional_stop', reason=reason)
                        stop = True
                    else:
                        raise ValueError('Unknown action')
                    request.rename(request.with_suffix('.done'))
                except Exception as error:
                    event('control_error', file=request.name, error=str(error))
                    request.rename(request.with_suffix('.rejected'))
                    if isinstance(value, dict) and value.get('action') == 'planned_reset' and reset_done:
                        reason = 'reset_control_error'
                        event('functional_stop', reason=reason)
                        stop = True
            if stop:
                break
    except BaseException as error:
        reason = 'reader_error'
        event('reader_error', error=repr(error))
        raise
    finally:
        if decoded:
            decoded.write(decoder.decode(b'', final=True))
        event('window_end', reason=reason, boots=boots)
        try:
            if port and port.is_open:
                event('close_attempt', fd=port.fileno())
                port.close()
                event('closed')
        finally:
            if raw:
                raw.close()
                decoded.close()
            events.close()
            (output / 'summary.json').write_text(json.dumps({'reason': reason, 'boots': boots,
                'segments': segment, 'elapsed_seconds': clock() - start,
                'electrical_reset_safety_validated': False}, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', default='/dev/ttyACM0')
    parser.add_argument('--output', required=True)
    parser.add_argument('--max-seconds', type=float, default=1200)
    parser.add_argument('--allow-planned-reset', action='store_true')
    parser.add_argument('--authorize-port-open', action='store_true')
    args = parser.parse_args()
    if not args.authorize_port_open:
        parser.error('Physical UART opening requires explicit approval and --authorize-port-open')
    if args.max_seconds <= 0:
        parser.error('max-seconds must be positive')
    # Lock BEFORE constructing/opening UART, independent of output directory.
    key = hashlib.sha256(os.path.realpath(args.port).encode()).hexdigest()[:24]
    with Path('/tmp/spuc-uart-' + key + '.lock').open('a') as owner:
        fcntl.flock(owner, fcntl.LOCK_EX | fcntl.LOCK_NB)
        import serial

        class AuditedSerial(serial.Serial):
            def _update_dtr_state(self):
                sink('dtr_ioctl_requested', value=self.dtr)
                super()._update_dtr_state()
                sink('dtr_ioctl_completed', value=self.dtr)

            def _update_rts_state(self):
                sink('rts_ioctl_requested', value=self.rts)
                super()._update_rts_state()
                sink('rts_ioctl_completed', value=self.rts)

        def factory(event):
            nonlocal_sink[0] = event
            port = AuditedSerial(port=None, baudrate=115200, timeout=0.2, exclusive=True)
            port.port = args.port
            port.dtr = False
            port.rts = False
            event('line_configuration_cached', dtr=False, rts=False,
                  note='Cached values do not guarantee neutral electrical opening or closing')
            return port

        nonlocal_sink = [None]
        def sink(kind, **values):
            nonlocal_sink[0](kind, **values)
        reset = None
        if args.allow_planned_reset:
            from esptool.reset import HardReset
            reset = lambda port: HardReset(port)()
        capture(factory, args.output, args.max_seconds, reset=reset)


if __name__ == '__main__':
    main()
