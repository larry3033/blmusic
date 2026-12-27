import threading
import unittest

from tuner import exchange, parse_status

STATUS = ('ready=1 error=ESP_OK hz=48000 stream=1 usbvol=-21.5 drop=0 gap=0 '
          'vol=-24 main=0 sub=-3 mute=0 mmute=0 smute=0 gain=-12 sgain=-12 xo=100 hp=1 inv=0')


class Port:
    in_waiting = 5

    def __init__(self, reply):
        self.buffer = bytearray(('I (12) boot: OK\r\n\x1b[31mE (0) log\x1b[0m\n' + reply + '\r\n').encode())

    def write(self, packet):
        self.sent = packet

    def read(self, n):
        piece = self.buffer[:n]
        del self.buffer[:n]
        return piece


class ProtocolTest(unittest.TestCase):
    def test_fragments_and_logs(self):
        port = Port(STATUS)
        reply = exchange(port, 'status', threading.Event())
        self.assertEqual(port.sent, b'status\n')
        self.assertEqual(parse_status(reply)['usbvol'], '-21.5')

    def test_invalid_data(self):
        self.assertIsNone(parse_status(STATUS.replace('xo=100', 'xo=1000')))
        self.assertIsNone(parse_status('I (1) log ' + STATUS))
        self.assertIsNone(parse_status('ready=1'))

    def test_acknowledgment_and_rejection(self):
        self.assertEqual(exchange(Port('OK saved'), 'save', threading.Event()), 'OK saved')
        with self.assertRaises(ValueError):
            exchange(Port('ERR amp offline'), 'regs', threading.Event())


if __name__ == '__main__':
    unittest.main()
