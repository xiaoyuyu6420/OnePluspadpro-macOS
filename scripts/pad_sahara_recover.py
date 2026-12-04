#!/usr/bin/env python3
"""Issue a standard reset to the bound OPD2404 in crash-dump mode."""

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import struct

import usb.core
import usb.util


def read(path, name):
    return (path / name).read_text().strip()


def crash_table(target, version, supported, log_path):
    # Sahara v2 memory-debug request. Use the target's advertised region index.
    response = struct.pack('<12I', 2, 48, version, supported, 0, 2, *([0] * 6))
    if target.write(0x01, response, timeout=1500) != len(response):
        raise ValueError('Incomplete Sahara HELLO response')
    header = bytes(target.read(0x81, 512, timeout=1500))
    if len(header) == 24 and struct.unpack_from('<II', header) == (0x10, 24):
        address, size = struct.unpack_from('<QQ', header, 8)
        request_type, opcode = struct.Struct('<IIQQ'), 0x11
        entry = struct.Struct('<QQQ20s20s')
    elif len(header) == 16 and struct.unpack_from('<II', header) == (9, 16):
        address, size = struct.unpack_from('<II', header, 8)
        request_type, opcode = struct.Struct('<4I'), 0x0a
        entry = struct.Struct('<III20s20s')
    else:
        raise ValueError('Unexpected Sahara memory-debug table header')
    if not address or not entry.size <= size <= 0xfff0 or size % entry.size:
        raise ValueError('Invalid Sahara memory-debug table size')
    def read_region(base, length):
        request = request_type.pack(opcode, request_type.size, base, length)
        if target.write(0x01, request, timeout=1500) != len(request):
            raise ValueError('Incomplete Sahara read request')
        raw = bytes(target.read(0x81, length, timeout=1500))
        if len(raw) != length:
            raise ValueError('Incomplete Sahara read response')
        return raw

    def label(buffer):
        return buffer.partition(b'\0')[0].decode('ascii', errors='replace')

    raw = read_region(address, size)
    regions = [{'address': hex(base), 'length': length, 'type': kind,
                'description': label(description), 'name': label(name)}
               for kind, base, length, description, name in entry.iter_unpack(raw)]
    if log_path is not None:
        # This is the tablet's UEFI_Log memory-map entry, confirmed by the
        # OPD2404 900e index. Never access any other advertised payload.
        matches = [region for region in regions
                   if (region['name'], region['address'], region['length']) ==
                   ('md_UEFI_LOG.BIN', '0x81ce4000', 0x10000)]
        if len(matches) != 1:
            raise ValueError('OPD2404 UEFI log region not advertised')
        log = bytearray()
        for offset in range(0, 0x10000, 0x7ff0):
            log.extend(read_region(0x81ce4000 + offset, min(0x7ff0, 0x10000 - offset)))
        with log_path.open('xb') as output:
            output.write(log)
    return regions


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', required=True, help='Observed USB route of this tablet')
    output = parser.add_mutually_exclusive_group(required=True)
    output.add_argument('--output', type=Path)
    output.add_argument('--watchdog-directory', type=Path,
                        help='Record an automatic reset if the tablet is still in crash-dump mode')
    parser.add_argument('--table', action='store_true', help='Record only the crash region index before reset')
    parser.add_argument('--uefi-log', type=Path, help='Save the fixed OPD2404 UEFI log region before reset')
    args = parser.parse_args()
    if not re.fullmatch(r'[0-9]+-[0-9]+(?:\.[0-9]+)*', args.port):
        parser.error('Invalid USB route')
    config = Path(__file__).resolve().parents[1] / 'device.json'
    serial = json.loads(config.read_text())['adb_serial']
    marker = re.compile(r'(?:^|_)SN:' + re.escape(serial) + r'(?:$|_)', re.IGNORECASE)
    node = Path('/sys/bus/usb/devices') / args.port
    try:
        vid = int(read(node, 'idVendor'), 16)
        pid = int(read(node, 'idProduct'), 16)
        product = read(node, 'product')
        bus, address = (int(read(node, key)) for key in ('busnum', 'devnum'))
    except FileNotFoundError:
        if args.watchdog_directory:
            return
        raise
    if (vid, pid) != (0x05c6, 0x900e) or not marker.search(product):
        if args.watchdog_directory:
            return
        parser.error('The port does not contain the bound tablet in crash-dump mode')
    matches = list(usb.core.find(find_all=True, idVendor=vid, idProduct=pid,
                                 bus=bus, address=address))
    if len(matches) != 1 or not marker.search(matches[0].product or ''):
        parser.error('The crash-dump USB identity changed')
    target = matches[0]
    if target.port_numbers != tuple(map(int, args.port.split('-', 1)[1].split('.'))):
        parser.error('The crash-dump USB route changed')
    now = datetime.now(timezone.utc)
    receipt = args.output
    if args.watchdog_directory:
        receipt = args.watchdog_directory / (now.strftime('%Y%m%dT%H%M%S.%fZ') + '.json')
    record = {'time': now.isoformat(), 'serial': serial,
              'port': args.port, 'product': product, 'vid': hex(vid), 'pid': hex(pid),
              'reset_sent': False, 'reset_acknowledged': False}
    claimed = False
    with receipt.open('x') as output:
        try:
            interface = target.get_active_configuration()[(0, 0)]
            if {endpoint.bEndpointAddress for endpoint in interface} != {0x01, 0x81}:
                raise ValueError('Unexpected Sahara USB endpoints')
            usb.util.claim_interface(target, 0)
            claimed = True
            hello = bytes(target.read(0x81, 512, timeout=3000))
            if len(hello) != 48 or struct.unpack_from('<II', hello) != (1, 48):
                raise ValueError('Unexpected Sahara HELLO')
            version, supported, maximum, mode = struct.unpack_from('<4I', hello, 8)
            record.update(version=version, supported=supported, maximum=maximum, mode=mode)
            if not (1 <= supported <= version <= 3 and mode == 2):
                raise ValueError('Expected a supported Sahara memory-debug HELLO')
            if args.table or args.uefi_log:
                try:
                    record['memory_debug_table'] = crash_table(target, version, supported, args.uefi_log)
                    if args.uefi_log:
                        record['uefi_log'] = str(args.uefi_log)
                except (ValueError, OSError) as error:
                    record['memory_debug_table_error'] = str(error)
            # SAHARA_RESET_CMD and SAHARA_RESET_RESP_CMD.
            packet = struct.pack('<II', 7, 8)
            record['reset_sent'] = target.write(1, packet, timeout=3000) == len(packet)
            if not record['reset_sent']:
                raise ValueError('Sahara RESET packet was incomplete')
            reply = bytes(target.read(0x81, 512, timeout=3000))
            record['reset_acknowledged'] = reply == struct.pack('<II', 8, 8)
            if not record['reset_acknowledged']:
                raise ValueError('Unexpected Sahara RESET response')
        except (ValueError, usb.core.USBError) as error:
            record['error'] = str(error)
            raise SystemExit(str(error)) from error
        finally:
            if claimed:
                try:
                    usb.util.release_interface(target, 0)
                except usb.core.USBError:
                    pass
            usb.util.dispose_resources(target)
            json.dump(record, output, indent=2)
            output.write('\n')
    print('Bound tablet acknowledged Sahara RESET.')


if __name__ == '__main__':
    main()
