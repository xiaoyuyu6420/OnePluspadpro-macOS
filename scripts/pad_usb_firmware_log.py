#!/usr/bin/env python3
"""Collect a bounded OPD2404 firmware log from its previously bound USB port."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import time

import usb.core
import usb.util


CHUNK = 4096
HEADER = struct.Struct('<8sI')
LIMIT = 256 * 1024
BULK_IN = 0x81


def collect(port, serial):
    sysfs = Path('/sys/bus/usb/devices') / port
    fields = {key: (sysfs / key).read_text().strip()
              for key in ('serial', 'product', 'idVendor', 'idProduct', 'busnum', 'devnum')}
    if (fields['serial'], fields['product'], fields['idVendor'], fields['idProduct']) != (
            serial, 'OPD2404 UEFI Log', '1209', '0001'):
        raise ValueError('USB log device does not match the bound tablet')
    devices = list(usb.core.find(find_all=True, idVendor=0x1209, idProduct=1,
                                bus=int(fields['busnum']), address=int(fields['devnum'])))
    route = tuple(map(int, port.split('-', 1)[1].split('.')))
    if len(devices) != 1 or devices[0].port_numbers != route:
        raise ValueError('USB log device changed routes')
    device = devices[0]
    if device.serial_number != serial or device.product != fields['product']:
        raise ValueError('USB log device changed identity')
    interface = device.get_active_configuration()[(0, 0)]
    endpoints = list(interface)
    if (interface.bInterfaceClass != 0xff or len(endpoints) != 1 or
            endpoints[0].bEndpointAddress != BULK_IN or
            usb.util.endpoint_type(endpoints[0].bmAttributes) != usb.util.ENDPOINT_TYPE_BULK):
        raise ValueError('Unexpected USB log interface')
    deadline = time.monotonic() + 13

    def read(size):
        while True:
            remaining = int((deadline - time.monotonic()) * 1000)
            if remaining < 1:
                raise TimeoutError('USB firmware log timed out')
            data = bytes(device.read(BULK_IN, size, timeout=remaining))
            if data:
                if len(data) != size:
                    raise ValueError('Incomplete USB firmware log transfer')
                return data
            # Ignore controller-generated terminating zero-length packets.

    usb.util.claim_interface(device, 0)
    try:
        magic, size = HEADER.unpack(read(HEADER.size))
        if magic != b'PADLOG01' or size > LIMIT:
            raise ValueError('Invalid OPD2404 USB log header')
        return b''.join(read(min(CHUNK, size - offset)) for offset in range(0, size, CHUNK))
    finally:
        try:
            usb.util.release_interface(device, 0)
        except usb.core.USBError:
            pass  # The firmware may have reset immediately after sending the log.
        usb.util.dispose_resources(device)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', required=True)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    if not re.fullmatch(r'[0-9]+-[0-9]+(?:\.[0-9]+)*', args.port):
        parser.error('Invalid USB route')
    config = json.loads((Path(__file__).resolve().parents[1] / 'device.json').read_text())
    try:
        data = collect(args.port, config['reserved_cdc_serial'])
        with args.output.open('xb') as output:
            output.write(data)
    except (OSError, ValueError) as error:
        raise SystemExit(str(error)) from error
    print(json.dumps({'path': str(args.output), 'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}))


if __name__ == '__main__':
    main()
