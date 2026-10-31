# AMV2 streams, each made of whole records of AmaRecTV captures or of records
# written to reach the codec's paths: both layouts, all three modes, raw and
# coded keyframes, the record that codes nothing, records that must be refused,
# the layout and mode found in a bare stream or given by an AVI's stream
# format, and interlacing.

# 88x44 RGB, modes A and C: a refused inter frame, a raw keyframe, mode C state
# primed from the units of a mode A frame and dropped by the next one
FATE_AMV2-$(call FRAMECRC, AMV2, AMAREC_AMV2) += fate-amv2-rgb
fate-amv2-rgb:            CMD = framecrc -video_size 88x44 -i $(TARGET_SAMPLES)/amv2/rgb-88x44.amv2

# 88x44 YUY2, modes B and C: the layout found from a mode C map, the mode from
# a mode B keyframe, and a mode C inter frame refused for want of a state
FATE_AMV2-$(call FRAMECRC, AMV2, AMAREC_AMV2) += fate-amv2-yuy2
fate-amv2-yuy2:           CMD = framecrc -video_size 88x44 -i $(TARGET_SAMPLES)/amv2/yuy2-88x44.amv2

# 320x240 YUY2 from the AmaRecTV clips Y2 (mode B) and Y3 (mode C)
FATE_AMV2-$(call FRAMECRC, AMV2, AMAREC_AMV2) += fate-amv2-y2-y3
fate-amv2-y2-y3:          CMD = framecrc -i $(TARGET_SAMPLES)/amv2/y2-y3.amv2

# AVI stream formats giving the layout, the mode and the interlace flag
FATE_AMV2-$(call FRAMECRC, AVI, AMAREC_AMV2) += fate-amv2-avi-r2-il
fate-amv2-avi-r2-il:      CMD = framecrc -i $(TARGET_SAMPLES)/amv2/r2-88x44-il.avi

FATE_AMV2-$(call FRAMECRC, AVI, AMAREC_AMV2) += fate-amv2-avi-y3-rgbin-il
fate-amv2-avi-y3-rgbin-il: CMD = framecrc -i $(TARGET_SAMPLES)/amv2/y3-88x44-rgbin-il.avi

FATE_SAMPLES_FFMPEG += $(FATE_AMV2-yes)
fate-amv2: $(FATE_AMV2-yes)
