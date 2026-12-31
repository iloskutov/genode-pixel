#!/usr/bin/env python3
#
# \brief  Prepare a video for test-vdec
# \author Ivan Loskutov
# \date   2026-12-28
#
# SPDX-License-Identifier: MIT
#
#   make_stream.py <video> <output dir> <name> <max frames>
#
# Writes for the first video stream (H.264, HEVC, VP8, VP9), by means of
# ffmpeg and ffprobe:
#
#   <name>.stream  the packets one after the other, H.264 and HEVC as Annex B
#   <name>.units   "<size> <timestamp in us>" of each packet, decode order
#   <name>.frames  "<CRC-32> <timestamp in us>" of each frame of ffmpeg's
#                  decode, display order, the CRC of its visible bytes as NV12
#
# and prints the attributes of the test's stream node.
#

import os, subprocess, sys, tempfile, zlib

video, out_dir, name, max_frames = sys.argv[1:5]

# removed: SEI, which may precede the header
FILTERS = { 'h264': 'h264_mp4toannexb,filter_units=remove_types=6',
            'hevc': 'hevc_mp4toannexb,filter_units=remove_types=39-40',
            'vp8': 'null', 'vp9': 'null' }

def run(*args):
	return subprocess.run(args, check=True, stdout=subprocess.PIPE).stdout

def ffmpeg(*args):
	run('ffmpeg', '-y', '-nostdin', '-loglevel', 'error', *args)

def probe(file, entries):
	text = run('ffprobe', '-loglevel', 'error', '-select_streams', 'v:0',
	           '-show_entries', entries, '-of', 'csv=p=0', file).decode()
	return [line.strip(',').split(',') for line in text.split()]

def header_size(data, codec):
	""" size of the parameter sets at the start of an Annex B packet """
	pos = 0
	while codec in ('h264', 'hevc'):
		start = data.find(b'\0\0\1', pos)
		if start < 0:
			break
		nal = data[start + 3]
		if (nal & 31) not in (7, 8) if codec == 'h264' else (nal >> 1 & 63) not in (32, 33, 34):
			break
		end = data.find(b'\0\0\1', start + 3)
		if end < 0:
			break
		pos = end - 1 if data[end - 1] == 0 else end
	return pos

codec = probe(video, 'stream=codec_name')[0][0]
if codec not in FILTERS:
	sys.exit(f'{video}: codec {codec} is not supported')

with tempfile.TemporaryDirectory() as tmp:
	cut, filtered, raw = (os.path.join(tmp, f) for f in ('cut.mkv', 'out.nut', 'out.nv12'))
	stream = os.path.join(out_dir, name + '.stream')

	# the timestamps of Matroska are milliseconds, for packets and frames alike
	ffmpeg('-i', video, '-map', '0:v:0', '-c', 'copy', '-frames:v', max_frames, cut)
	ffmpeg('-i', cut, '-c', 'copy', '-bsf:v', FILTERS[codec], '-f', 'data', '-map', '0:v:0', stream)
	ffmpeg('-i', cut, '-c', 'copy', '-bsf:v', FILTERS[codec], '-f', 'framecrc', filtered)
	ffmpeg('-i', cut, '-fps_mode', 'passthrough', '-f', 'rawvideo', '-pix_fmt', 'nv12', raw)

	# framecrc: stream, dts, pts, duration, size, crc
	sizes = [int(line.split(',')[4]) for line in open(filtered) if line[0] != '#']
	units = [int(pts) * 1000 for pts, in probe(cut, 'packet=pts')]
	times = [int(pts) * 1000 for pts, in probe(cut, 'frame=pts')]
	width, height = (int(v) for v in probe(cut, 'stream=width,height')[0])
	data, nv12 = open(stream, 'rb').read(), open(raw, 'rb').read()

frame_size = width*height + 2*((width + 1)//2)*((height + 1)//2)

if len(sizes) != len(units) or sum(sizes) != len(data) or len(nv12) != len(times)*frame_size:
	sys.exit(f'{video}: packets, frames and timestamps do not match')

with open(os.path.join(out_dir, name + '.units'), 'w') as f:
	for size, time in zip(sizes, units):
		f.write(f'{size} {time}\n')

with open(os.path.join(out_dir, name + '.frames'), 'w') as f:
	for i, time in enumerate(times):
		f.write(f'{zlib.crc32(nv12[i*frame_size:(i + 1)*frame_size])} {time}\n')

print(f'name: {name} | codec: {codec} | header: {header_size(data[:sizes[0]], codec)}')
