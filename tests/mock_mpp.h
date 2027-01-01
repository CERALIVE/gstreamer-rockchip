#ifndef CERALIVE_MOCK_MPP_H
#define CERALIVE_MOCK_MPP_H

#include <rockchip/rk_mpi.h>

typedef struct {
  int width, height, hor_stride, ver_stride;
  int fps_in_num, fps_in_denorm, fps_out_num, fps_out_denorm;
  int bitrate, h264_level, h265_level;
  unsigned frame_hor_stride, frame_ver_stride;
} MockEncPicture;

void mpp_mock_fail_next_create(void);
void mpp_mock_enc_cfg_reject_key(const char *key);
void mpp_mock_enc_omit_input_frame(unsigned ordinal);
int mpp_mock_enc_picture(unsigned index, MockEncPicture *picture);
unsigned mpp_mock_enc_rejected_writes(const char *key);
unsigned mpp_mock_enc_duplicate_dequeues(void);
void mpp_mock_dec_arm(unsigned width, unsigned height);
/* Run once on this thread after an empty snapshot, before checking EOS. */
void mpp_mock_dec_on_empty_poll(void (*submit)(MppCtx, MppApi *), MppApi *api);
void mpp_mock_dec_set_output_buffers(int enabled);
void mpp_mock_dec_set_frame_format(MppFrameFormat format);
void mpp_mock_dec_set_strides(unsigned pitch, unsigned plane_height);
void mpp_mock_dec_set_put_result(unsigned buffer_full_count, MPP_RET terminal);
void mpp_mock_dec_swallow_eos(int enabled);
unsigned mpp_mock_dec_accepted_eos(void);
void mpp_mock_dec_plan_flags(unsigned ordinal, int damaged, int discard, int eos);
void mpp_mock_dec_fail_next_ready(void);
void mpp_mock_dec_set_next_output_result(MPP_RET result);
unsigned mpp_mock_dec_format_requests(void);
MppFrameFormat mpp_mock_dec_requested_format(void);
void mpp_mock_jpeg_reject_input(int enabled);
void mpp_mock_jpeg_set_input_timeouts(unsigned count);
void mpp_mock_jpeg_fail_next_conversion(void);
void mpp_mock_rga_set_enabled(int enabled);
unsigned mpp_mock_jpeg_attached(void);
unsigned mpp_mock_jpeg_released(void);
unsigned mpp_mock_dec_double_deinits(void);
unsigned mpp_mock_dec_live_packets(void);
unsigned mpp_mock_dec_live_output_buffers(void);
void mpp_mock_dec_disarm(void);
void mpp_mock_dec_release_packets(void);

#endif
