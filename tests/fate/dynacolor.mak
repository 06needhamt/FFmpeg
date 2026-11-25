DYNACOLOR_SAMPLE = $(TARGET_SAMPLES)/dynacolor/dynacolor-camera-keyframe

FATE_DYNACOLOR-$(call FRAMECRC, DYNACOLOR, MPEG4, EXTRACT_EXTRADATA_BSF) += fate-dynacolor-demux
fate-dynacolor-demux: CMD = framecrc -i $(DYNACOLOR_SAMPLE) -c copy -copyinkf

FATE_DYNACOLOR-$(call DEMDEC, DYNACOLOR, MPEG4) += fate-dynacolor-seek
fate-dynacolor-seek: libavformat/tests/seek$(EXESUF)
fate-dynacolor-seek: CMD = run libavformat/tests/seek$(EXESUF) $(DYNACOLOR_SAMPLE) -duration 3 -frames 2

# The packets demuxed from the remuxed file must match fate-dynacolor-demux,
# except for the corrupt flag of the truncated last packet of the sample.
# The input is copied without probing for dimensions.
FATE_DYNACOLOR-$(call REMUX, DYNACOLOR, MPEG4_DECODER EXTRACT_EXTRADATA_BSF) += fate-dynacolor-remux
fate-dynacolor-remux: CMD = stream_remux dynacolor $(DYNACOLOR_SAMPLE) "-nofind_stream_info" dynacolor "-map 0 -map_metadata 0 -copyinkf" "" "-c copy -copyinkf"

# H.264 in MP4: the muxer converts the stream to Annex B with in-band SPS/PPS.
FATE_DYNACOLOR-$(call REMUX, DYNACOLOR, MOV_DEMUXER H264_DECODER H264_PARSER EXTRACT_EXTRADATA_BSF) += fate-dynacolor-h264
fate-dynacolor-h264: CMD = stream_remux mov $(TARGET_SAMPLES)/h264/h264_3bf_nopyramid_nobsrestriction.mp4 "" dynacolor "-map 0:v" "" "-c copy"

# Annex B H.264 with an AUD but no in-band SPS/PPS: the muxer inserts them
# from extradata after the AUD, which must stay first.
FATE_DYNACOLOR-$(call REMUX, DYNACOLOR, MOV_DEMUXER H264_DECODER H264_PARSER EXTRACT_EXTRADATA_BSF H264_MP4TOANNEXB_BSF H264_METADATA_BSF FILTER_UNITS_BSF) += fate-dynacolor-h264-aud
fate-dynacolor-h264-aud: CMD = stream_remux mov $(TARGET_SAMPLES)/h264/h264_3bf_nopyramid_nobsrestriction.mp4 "" dynacolor "-map 0:v -bsf:v h264_mp4toannexb,h264_metadata=aud=insert,filter_units=remove_types=7-8" "" "-c copy"

# A non-IDR recovery point needs the parameter sets that the muxer got
# from probing, even when the in-band copies have been removed.
FATE_DYNACOLOR-$(call REMUX, DYNACOLOR, H264_DEMUXER H264_DECODER H264_PARSER EXTRACT_EXTRADATA_BSF FILTER_UNITS_BSF CBS_H264 SETTS_BSF) += fate-dynacolor-h264-recovery
fate-dynacolor-h264-recovery: CMD = stream_remux h264 $(TARGET_SAMPLES)/h264/intra_refresh.h264 "" dynacolor "-map 0:v -bsf:v filter_units=remove_types=7-8,setts=ts=N*DURATION -frames:v 30" "" "-c copy -copyinkf -frames:v 1"

# Recovery points are keyframes, as for the H.264 parser: list them.
FATE_DYNACOLOR-$(call REMUX, DYNACOLOR, H264_DEMUXER H264_DECODER H264_PARSER EXTRACT_EXTRADATA_BSF SETTS_BSF NOISE_BSF) += fate-dynacolor-h264-recovery-keys
fate-dynacolor-h264-recovery-keys: CMD = stream_remux h264 $(TARGET_SAMPLES)/h264/intra_refresh.h264 "" dynacolor "-map 0:v -bsf:v setts=ts=N*DURATION" "" "-c copy -bsf:v noise=drop=not(key)"

# Data partition A carries the slice header: the parameter sets its slices
# refer to must be inserted, the decoded frames show that they are.
FATE_DYNACOLOR-$(call REMUX, DYNACOLOR, H264_DEMUXER H264_DECODER H264_PARSER EXTRACT_EXTRADATA_BSF FILTER_UNITS_BSF CBS_H264 SETTS_BSF RAWVIDEO_ENCODER) += fate-dynacolor-h264-dpa
fate-dynacolor-h264-dpa: CMD = stream_remux h264 $(TARGET_SAMPLES)/h264/data_partitioning_ab.h264 "" dynacolor "-map 0:v -bsf:v filter_units=remove_types=7-8,setts=ts=N*DURATION" "" ""

# I-pictures using a single reference frame are keyframes, as for the H.264
# parser: all pictures of this sample are.
FATE_DYNACOLOR-$(call REMUX, DYNACOLOR, H264_DEMUXER H264_DECODER H264_PARSER EXTRACT_EXTRADATA_BSF SETTS_BSF) += fate-dynacolor-h264-intra-keys
fate-dynacolor-h264-intra-keys: CMD = stream_remux h264 $(TARGET_SAMPLES)/h264/data_partitioning_ab.h264 "" dynacolor "-map 0:v -bsf:v setts=ts=N*DURATION" "" "-c copy"

# MPEG-4 with B-frames and the VOL header only in extradata: the muxer
# repeats it on keyframes, also without automatic bitstream filters, and
# writes B-pictures as such.
FATE_DYNACOLOR_FFMPEG-$(call TRANSCODE, MPEG4, DYNACOLOR, LAVFI_INDEV TESTSRC2_FILTER WRAPPED_AVFRAME_DECODER EXTRACT_EXTRADATA_BSF) += fate-dynacolor-mpeg4
fate-dynacolor-mpeg4: CMD = transcode lavfi "testsrc2=size=176x144:rate=25:duration=3" dynacolor "-c:v mpeg4 -g 25 -bf 2 -flags +global_header -fflags -autobsf -metadata creation_time=2009-01-21T14:21:08Z" "-c copy"

# MPEG-4 with packed B-frames from AVI: the muxer unpacks them with
# mpeg4_unpack_bframes, so that each record holds one picture.
FATE_DYNACOLOR-$(call REMUX, DYNACOLOR, AVI_DEMUXER MPEG4_DECODER MPEG4_UNPACK_BFRAMES_BSF EXTRACT_EXTRADATA_BSF) += fate-dynacolor-mpeg4-packed
fate-dynacolor-mpeg4-packed: CMD = stream_remux avi $(TARGET_SAMPLES)/mpeg4/packed_bframes.avi "" dynacolor "-map 0:v" "" "-c copy"

# MPEG-4 changing resolution, with the VOL header in band only on the first
# keyframe of each part: the muxer repeats the current VOL on the following
# keyframes, the decoded frame sizes show which one.
tests/data/fate/dynacolor-mpeg4-res.m4v: TAG = GEN
tests/data/fate/dynacolor-mpeg4-res.m4v: ffmpeg$(PROGSSUF)$(EXESUF) | tests/data/fate
	$(M)for s in 176x144 128x96; do \
	$(TARGET_EXEC) $(TARGET_PATH)/$< -nostdin -f lavfi -i testsrc2=s=$$s:r=25:d=1 -c:v mpeg4 -g 10 \
	-strict very -threads 1 -dct fastint -idct simple -flags +bitexact -fflags +bitexact \
	-f m4v -y $(TARGET_PATH)/$@.$$s 2>/dev/null || exit 1; done; \
	$(TARGET_EXEC) $(TARGET_PATH)/$< -nostdin -f m4v \
	-i "concat:$(TARGET_PATH)/$@.176x144|$(TARGET_PATH)/$@.128x96" -c copy \
	-f m4v -fflags +bitexact -y $(TARGET_PATH)/$@ 2>/dev/null

FATE_DYNACOLOR_FFMPEG-$(call ENCDEC, MPEG4, DYNACOLOR, M4V_MUXER M4V_DEMUXER MPEG4VIDEO_PARSER CONCAT_PROTOCOL LAVFI_INDEV TESTSRC2_FILTER EXTRACT_EXTRADATA_BSF WRAPPED_AVFRAME_DECODER RAWVIDEO_ENCODER FRAMECRC_MUXER PIPE_PROTOCOL) += fate-dynacolor-mpeg4-res
fate-dynacolor-mpeg4-res: tests/data/fate/dynacolor-mpeg4-res.m4v
fate-dynacolor-mpeg4-res: CMD = stream_remux m4v $(TARGET_PATH)/tests/data/fate/dynacolor-mpeg4-res.m4v "" dynacolor "-map 0:v" "" "-noautoscale"

# Two channels with keyframes at the same times. After each seek, the
# keyframes of both channels keep the timestamps of linear reading; the other
# records of a channel are estimated until its next indexed keyframe.
tests/data/fate/dynacolor-channels.dyna: TAG = GEN
tests/data/fate/dynacolor-channels.dyna: ffmpeg$(PROGSSUF)$(EXESUF) | tests/data/fate
	$(M)$(TARGET_EXEC) $(TARGET_PATH)/$< -nostdin -f lavfi -i testsrc2=s=176x144:r=25:d=3 \
	-f lavfi -i testsrc2=s=128x96:r=25:d=3 -map 0 -map 1 -c:v mpeg4 -g 10 -threads 1 \
	-dct fastint -idct simple -flags +bitexact -fflags +bitexact -y $(TARGET_PATH)/$@ 2>/dev/null

FATE_DYNACOLOR_FFMPEG-$(call ENCDEC, MPEG4, DYNACOLOR, LAVFI_INDEV TESTSRC2_FILTER WRAPPED_AVFRAME_DECODER EXTRACT_EXTRADATA_BSF) += fate-dynacolor-seek-channels
fate-dynacolor-seek-channels: libavformat/tests/seek$(EXESUF) tests/data/fate/dynacolor-channels.dyna
fate-dynacolor-seek-channels: CMD = run libavformat/tests/seek$(EXESUF) $(TARGET_PATH)/tests/data/fate/dynacolor-channels.dyna -duration 3 -frames 4

FATE_SAMPLES_FFMPEG += $(FATE_DYNACOLOR-yes)
FATE_FFMPEG += $(FATE_DYNACOLOR_FFMPEG-yes)
fate-dynacolor: $(FATE_DYNACOLOR-yes) $(FATE_DYNACOLOR_FFMPEG-yes)
