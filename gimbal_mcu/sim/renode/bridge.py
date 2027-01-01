# Runs inside Renode's IronPython monitor. Moves mailbox bytes between the machine and the
# host plant over a loopback socket, one lockstep request at a time. No validation here.
# Commands: step <request hex> <run us>, mask, patch <offset>:<hex>, recommit <response hex>,
# reset <boot id>, quit.
import clr
clr.AddReference('System.Net.Sockets')
from System import Array, Byte
from System.IO import StreamReader
from System.Net.Sockets import TcpClient
from System.Text import Encoding
from Antmicro.Renode.Peripherals.Bus import Access, SysbusAccessWidth

REQUEST, RESPONSE = 0x60000000, 0x60001000
BODY = 108  # bytes before the response commit word
machine = monitor.Machine
bus = machine.SystemBus
commits = []
patches = []


def unhex(text):
    return [int(text[i:i + 2], 16) for i in range(0, len(text), 2)]


def write(address, values):
    bus.WriteBytes(Array[Byte]([Byte(v) for v in values]), address)


def committed(value):
    """Called on each write of the response commit word. Snapshot what the host may read."""
    tail = [(value >> shift) & 255 for shift in (0, 8, 16, 24)]
    while patches:
        offset, values = patches.pop(0)
        for i, v in enumerate(values):
            if offset + i < BODY:
                write(RESPONSE + offset + i, [v])
            else:
                tail[offset + i - BODY] = v
    commits.append(''.join('%02x' % b for b in list(bus.ReadBytes(RESPONSE, BODY)) + tail))


bus.AddWatchpointHook(RESPONSE + BODY, SysbusAccessWidth.DoubleWord, Access.Write,
                      lambda cpu, address, width, value: committed(int(value)))


def serve(port):
    client = TcpClient('127.0.0.1', port)
    client.NoDelay = True
    stream = client.GetStream()
    reader = StreamReader(stream)
    while True:
        line = reader.ReadLine()
        if line is None or line == 'quit':
            break
        name, _, rest = line.partition(' ')
        if name == 'step':
            request, duration = rest.split()
            data = unhex(request)
            write(REQUEST, data[:-4])
            bus.WriteDoubleWord(REQUEST + len(data) - 4, sum(b << (8 * i) for i, b in enumerate(data[-4:])))
            del commits[:]
            monitor.Parse('emulation RunFor "%.6f"' % (int(duration) / 1e6))
            reply = ','.join(commits) or '-'
        elif name == 'mask':
            bus.WriteDoubleWord(0xe000e010, 5)  # SysTick counts on, its exception is off
            reply = 'ok'
        elif name == 'patch':
            offset, values = rest.split(':')
            patches.append((int(offset), unhex(values)))
            reply = 'ok'
        elif name == 'recommit':
            # A real second bus transaction on the mailbox.
            data = unhex(rest)
            del commits[:]
            write(RESPONSE, data[:BODY])
            bus.WriteDoubleWord(RESPONSE + BODY, sum(b << (8 * i) for i, b in enumerate(data[BODY:])))
            reply = ','.join(commits) or '-'
        elif name == 'reset':
            monitor.Parse('machine Reset')
            bus.WriteDoubleWord(0x40003008, int(rest))
            reply = 'ok'
        else:
            reply = 'unknown'
        data = Encoding.ASCII.GetBytes(reply + '\n')
        stream.Write(data, 0, data.Length)
    client.Close()
