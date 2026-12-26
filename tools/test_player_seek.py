#!/usr/bin/env python3
"""Exercise seeking and SD-error recovery in an isolated single-ROM directory.

Launch a separate emulator with --headless --paused --unthrottled --api-port.
The ROM directory must contain only the test package so the bootloader selects
it automatically. Uses the player's ELF symbols, not hard-coded SRAM addresses.
Checks held seeks, EOF, menu return, replay, and a rejected seek-table read.
"""
import argparse
import json
import socket
import time
from pathlib import Path


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('rom', type=Path)
    ap.add_argument('--elf', type=Path, required=True)
    ap.add_argument('--port', type=int, required=True)
    ap.add_argument('--token-wait', type=int, default=64)
    ap.add_argument('--timeout', type=int, default=600)
    args = ap.parse_args()
    with socket.create_connection(('127.0.0.1', args.port), timeout=10) as sock:
        stream = sock.makefile('rb')
        json.loads(stream.readline())

        def command(text):
            sock.sendall((text + '\n').encode())
            reply = json.loads(stream.readline())
            if not reply.get('ok'):
                raise RuntimeError((text, reply))
            return reply

        def run_wait(frames):
            command(f'RUN_FRAMES {frames}')
            deadline = time.monotonic() + args.timeout
            while not command('GET_STATE')['paused']:
                if time.monotonic() > deadline:
                    command('PAUSE')
                    raise TimeoutError('emulator did not finish requested frames')
                time.sleep(.1)

        command('BREAK CLEAR ALL')
        command('SD_FAULT CLEAR ALL')
        command('LOAD_ROM WAIT ' + args.rom.resolve().as_posix())
        command('LOAD_SYMBOLS ' + args.elf.resolve().as_posix())
        def address(name): return command('READ_SYMBOL ' + name)['addr']
        state_addr=address('playback_start')
        error_addr=address('menu_stream_error')
        starve_addr=address('rle3_stream_error')
        def read(addr): return command(f'READ_MEM SRAM {addr} 1')['values'][0]
        def run(frames,mask=0,hold=None):
            command(f'SET_INPUT 0 {mask} {hold if hold is not None else (8 if mask else 1)}')
            run_wait(frames)
        def check(label,state):
            observed=read(state_addr);error=read(error_addr);starved=read(starve_addr)
            print(json.dumps({'check':label,'state':observed,'error':error,'starved':starved}),flush=True)
            assert observed==state,(label,observed,state)
            assert not starved,(label,'FIFO starved')
            return error
        try:
            run(1200);check('boot menu',2)
            command(f'SD_SET read_wait_bytes {args.token_wait}')
            run(120,8);check('start',1)
            run(600,128,600);check('held RIGHT through EOF',2)
            run(120,8);check('restart after EOF',1)
            run(60,128,60);run(60);check('forward seek',1)
            run(120,4);check('SELECT after seek',2)
            run(120,8);check('restart after SELECT',1)
            run(60,128,60);run(60);check('forward again',1)
            run(180,64,180);run(60);check('held LEFT',1)
            run(120,4);check('SELECT after rewind',2)
            run(120,8);check('start before error',1)
            command('SD_FAULT SET 0 REJECT 4 ONCE CMD 17')
            run(180,128,8);assert check('rejected seek-table read',2)==2
            command('SD_FAULT CLEAR ALL')
            run(120,8);assert check('restart after error',1)==0
            run(120,4);check('final menu',2)
        finally:
            command('SD_FAULT CLEAR ALL')
        print('PASS: held seeking, EOF, menu return, and SD-error recovery',flush=True)

if __name__=='__main__':main()
