#
# \brief  Test of a V4L2 stateful decoder
# \author Ivan Loskutov
# \date   2026-12-28
#
# SPDX-License-Identifier: MIT
#
# Decode an H.264 stream with the V4L2 decoder of a Linux guest, in the way of
# Android (the V4L2 interface for stateful decoders by the book):
#
# - the buffers for the frames are allocated when the event
#   V4L2_EVENT_SOURCE_CHANGE reports the size,
# - optionally a seek to the start of the stream in the midst of it, by
#   STREAMOFF and STREAMON of both queues,
# - at the end V4L2_DEC_CMD_STOP, until the buffer with V4L2_BUF_FLAG_LAST and
#   the event V4L2_EVENT_EOS,
# - with a virtio-gpu device, also into buffers of the GPU (DMABUF), one per
#   plane.
#
#   python3 v4l2_decode.py <framed stream> <access units> <MD5 of the frames>
#
# The stream has the format of 'v4l2-ctl --stream-from-hdr'.
#

import ctypes, fcntl, hashlib, mmap, os, select, struct, sys

W, R, RW = 1, 2, 3
OUT, CAP = 10, 9                       # V4L2_BUF_TYPE_VIDEO_*_MPLANE
MMAP, DMABUF = 1, 4                    # V4L2_MEMORY_*
EOS, SOURCE_CHANGE, LAST, ERROR = 2, 5, 0x100000, 0x40

GPU = '/dev/dri/renderD128'


def ioctl(fd, direction, nr, data, magic='V'):
    buf = bytearray(data)
    fcntl.ioctl(fd, direction << 30 | len(buf) << 16 | ord(magic) << 8 | nr, buf)
    return buf


# a buffer of virtio-gpu, a texture of one byte per pixel: mapping, DMABUF
def gpu_buffer(gpu, width, height):
    size = (width*height + 4095) & ~4095
    # DRM_IOCTL_VIRTGPU_RESOURCE_CREATE: PIPE_TEXTURE_2D, R8_UNORM, SAMPLER_VIEW
    handle = struct.unpack_from('I', ioctl(gpu, RW, 0x44, struct.pack(
        '14I', 2, 64, 1 << 3, width, height, 1, 1, 0, 0, 0, 0, 0, size, width), 'd'), 40)[0]
    offset = struct.unpack_from('Q', ioctl(gpu, RW, 0x41, struct.pack('Q2I', 0, handle, 0), 'd'))[0]
    # DRM_IOCTL_PRIME_HANDLE_TO_FD
    fd = struct.unpack_from('i', ioctl(gpu, RW, 0x2d, struct.pack(
        '2Ii', handle, os.O_RDWR | os.O_CLOEXEC, -1), 'd'), 8)[0]
    return mmap.mmap(gpu, size, offset=offset), fd


class Queue:
    def __init__(self, fd, kind, gpu=None):
        self.fd, self.kind, self.gpu, self.maps, self.dmabufs = fd, kind, gpu, [], []
        self.memory = MMAP if gpu is None else DMABUF
        self.planes = ctypes.create_string_buffer(64 * 8)

    def request(self, count, width=0, height=0):
        for buf in self.maps:
            for plane in buf:
                plane.close()
        for buf in self.dmabufs:
            for plane in buf:
                os.close(plane)
        self.maps, self.dmabufs = [], []
        reply = ioctl(self.fd, RW, 8, struct.pack('5I', count, self.kind, self.memory, 0, 0))
        for i in range(struct.unpack_from('I', reply)[0]):
            if self.memory == DMABUF:
                planes = [gpu_buffer(self.gpu, width, h) for h in (height, height//2)]
                self.maps.append([p[0] for p in planes])
                self.dmabufs.append([p[1] for p in planes])
                continue
            n = self.buffer(9, i)[5]
            self.maps.append([mmap.mmap(self.fd, length, offset=offset) for length, offset in
                              [struct.unpack_from('2I', self.planes, 64*p + 4) for p in range(n)]])

    # QUERYBUF, QBUF, DQBUF: index, flags, timestamp, sequence, bytes used, planes
    def buffer(self, nr, index=0, used=0, us=0):
        ctypes.memset(self.planes, 0, len(self.planes))
        struct.pack_into('I', self.planes, 0, used)
        planes = 8
        if self.dmabufs:
            planes = len(self.dmabufs[index])
            for p in range(planes):
                struct.pack_into('2Ii', self.planes, 64*p, 0, len(self.maps[index][p]),
                                 self.dmabufs[index][p])
        b = ioctl(self.fd, RW, nr, struct.pack(
            '6I2q16x2IQ2I2I', index, self.kind, 0, 0, 0, 0, us // 10**6, us % 10**6,
            0, self.memory, ctypes.addressof(self.planes), planes, 0, 0, 0))
        index, _, _, flags, _, _, s, us, seq, _, _, n = struct.unpack_from('6I2q16x2IQI', b)
        return index, flags, s * 10**6 + us, seq, \
               [struct.unpack_from('I', self.planes, 64*p)[0] for p in range(n)], n

    def dequeue(self):
        try:
            return self.buffer(17)
        except BlockingIOError:
            return None

    def stream(self, on):
        ioctl(self.fd, W, 18 if on else 19, struct.pack('I', self.kind))


def decode(units, fourcc, flush_at, gpu=None):
    fd = os.open('/dev/video0', os.O_RDWR | os.O_NONBLOCK)
    out, cap = Queue(fd, OUT), Queue(fd, CAP, gpu)

    for event in EOS, SOURCE_CHANGE:
        ioctl(fd, W, 90, struct.pack('8I', event, 0, 0, 0, 0, 0, 0, 0))

    for kind, fmt in (OUT, b'H264'), (CAP, fourcc):
        f = ioctl(fd, RW, 4, struct.pack('2I', kind, 0).ljust(208, b'\0'))
        f[16:20] = fmt
        ioctl(fd, RW, 5, f)

    out.request(4)
    out.stream(True)

    poll, free, base = select.poll(), list(range(len(out.maps))), 0
    todo, times, md5 = list(enumerate(units)), [], hashlib.md5()
    streaming = stopped = last = eos = False

    while not (last and eos):

        while todo and free:
            n, unit = todo.pop(0)
            i = free.pop(0)
            out.maps[i][0][:len(unit)] = unit
            out.buffer(15, i, len(unit), base + n*40000)
        if not todo and not stopped:
            ioctl(fd, RW, 96, struct.pack('I', 1).ljust(72, b'\0'))
            stopped = True

        poll.register(fd, select.POLLPRI | (select.POLLIN if streaming and not last else 0)
                                         | (select.POLLOUT if todo else 0))
        if not poll.poll(5000):
            raise TimeoutError(f'{len(times)} frames, last {last}, eos {eos}')

        while True:
            try:
                kind = struct.unpack_from('I', ioctl(fd, R, 89, bytes(136)))[0]
            except FileNotFoundError:
                break
            if kind == EOS:
                eos = True
            if kind == SOURCE_CHANGE:
                f = ioctl(fd, RW, 4, struct.pack('2I', CAP, 0).ljust(208, b'\0'))
                print('format', *struct.unpack_from('2I4s', f, 8), 'planes', f[188])
                if streaming:
                    cap.stream(False)
                cap.request(5, *struct.unpack_from('2I', f, 8))
                for i in range(len(cap.maps)):
                    cap.buffer(15, i)
                cap.stream(True)
                streaming = True

        while (b := out.dequeue()):
            free.append(b[0])

        while streaming and not last and (b := cap.dequeue()):
            index, flags, us, seq, used, _ = b
            if flags & LAST:
                last = True
                break
            if flags & ERROR:
                print('frame with an error')
            for plane, size in zip(cap.maps[index], used):
                md5.update(plane[:size])
            times.append(us)

            if len(times) == flush_at:
                for q in out, cap:
                    q.stream(False)
                flush_at, base, free = 0, 10**7, list(range(len(out.maps)))
                todo, times, md5 = list(enumerate(units)), [], hashlib.md5()
                stopped = eos = False
                for i in range(len(cap.maps)):
                    cap.buffer(15, i)
                for q in out, cap:
                    q.stream(True)
                break
            cap.buffer(15, index)

    for q in out, cap:
        q.stream(False)
        q.request(0)
    os.close(fd)
    return md5.hexdigest(), times == [base + n*40000 for n in range(len(units))]


def main():
    data, units, pos = open(sys.argv[1], 'rb').read(), [], 0
    for _ in range(int(sys.argv[2])):
        magic, size = struct.unpack_from('>4sI', data, pos)
        assert magic == b'Vhdr'
        units.append(data[pos + 8:pos + 8 + size])
        pos += 8 + size

    tests = [('plain', b'NV12', 0), ('flush', b'NV12', 10),
             ('flush at the end', b'NV12', len(units)), ('two planes', b'NM12', 0)]
    if os.path.exists(GPU):
        gpu = os.open(GPU, os.O_RDWR)
        tests += [('GPU buffers', b'NM12', 0, gpu), ('GPU buffers, flush', b'NM12', 10, gpu)]

    for name, *args in tests:
        md5, in_time = decode(units, *args)
        ok = md5 == sys.argv[3] and in_time
        print(f'v4l2_decode {name}:', 'OK' if ok else f'FAIL, {md5}, timestamps {in_time}')


main()
