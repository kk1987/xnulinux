# SPDX-License-Identifier: GPL-2.0-only
CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -pthread
FFMPEG_CFLAGS := $(shell pkg-config --cflags libavcodec libavutil)
FFMPEG_LIBS   := $(shell pkg-config --libs libavcodec libavutil)
FFMT_LIBS     := $(shell pkg-config --libs libavformat libavcodec libavutil)

OBJS = video_engine.o decoder.o nvdec.o encoder.o

all: xnu-videod

%.o: %.cpp video_host.h nvdec.h vtwire.h XnuVideoProto.h foreign_mem.h
	$(CXX) $(CXXFLAGS) $(FFMPEG_CFLAGS) -c -o $@ $<

xnu-videod: xnu_videod.o $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ xnu_videod.o $(OBJS) $(FFMPEG_LIBS)

test_xnu_video: test_xnu_video.cpp $(OBJS)
	$(CXX) $(CXXFLAGS) $(FFMPEG_CFLAGS) -o $@ test_xnu_video.cpp $(OBJS) $(FFMT_LIBS)

test: test_xnu_video
	./test_xnu_video

clean:
	rm -f *.o xnu-videod test_xnu_video
