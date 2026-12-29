#[cfg(target_os = "android")]
mod android;
#[cfg(any(target_os = "android", test))]
mod pacing;

use alvr_common::anyhow::Result;
use alvr_session::{CodecType, MediacodecProperty};
use std::time::Duration;

#[derive(Clone, Default, PartialEq)]
pub struct VideoDecoderConfig {
    pub codec: CodecType,
    pub force_software_decoder: bool,
    pub max_buffering_frames: f32,
    pub buffering_history_weight: f32,
    pub options: Vec<(String, MediacodecProperty)>,
    pub config_buffer: Vec<u8>,
}

pub struct VideoDecoderSink {
    #[cfg(target_os = "android")]
    inner: android::VideoDecoderSink,
}

impl VideoDecoderSink {
    // returns true if frame has been successfully enqueued
    #[allow(unused_variables)]
    pub fn push_nal(&mut self, timestamp: Duration, nal: &[u8]) -> bool {
        #[cfg(target_os = "android")]
        {
            alvr_common::show_err(self.inner.push_frame_nal(timestamp, nal)).unwrap_or(false)
        }
        #[cfg(not(target_os = "android"))]
        false
    }
}

pub struct VideoDecoderSource {
    #[cfg(target_os = "android")]
    inner: android::VideoDecoderSource,
}

impl VideoDecoderSource {
    /// If a frame is available, return the timestamp and the AHardwareBuffer.
    pub fn get_frame(&mut self) -> Option<(Duration, *mut std::ffi::c_void)> {
        #[cfg(target_os = "android")]
        {
            self.inner.dequeue_frame(None, Duration::ZERO)
        }
        #[cfg(not(target_os = "android"))]
        None
    }

    /// Drain any `AHardwareBuffer` pointers retired by the decoder since the last call.
    pub fn drain_removed_buffers(&self, out: &mut Vec<*mut std::ffi::c_void>) {
        #[cfg(target_os = "android")]
        self.inner.drain_removed_buffers(out);
        #[cfg(not(target_os = "android"))]
        out.clear();
    }

    /// Wait up to `timeout` for a decoded image for an OpenXR display refresh.
    /// The buffer is valid until the next call to either frame getter.
    pub fn get_frame_for_display(
        &mut self,
        vsync_time: Duration,
        frame_interval: Duration,
        timeout: Duration,
    ) -> Option<(Duration, *mut std::ffi::c_void)> {
        #[cfg(target_os = "android")]
        {
            self.inner
                .dequeue_frame(Some((vsync_time, frame_interval)), timeout)
        }
        #[cfg(not(target_os = "android"))]
        {
            let _ = (vsync_time, frame_interval, timeout);
            None
        }
    }
}

// report_frame_decoded: (target_timestamp: Duration) -> ()
#[allow(unused_variables)]
pub fn create_decoder(
    config: VideoDecoderConfig,
    report_frame_decoded: impl Fn(Result<Duration>) + Send + Sync + 'static,
) -> (VideoDecoderSink, VideoDecoderSource) {
    #[cfg(target_os = "android")]
    {
        let (sink, source) = android::video_decoder_split(
            config.clone(),
            config.config_buffer,
            report_frame_decoded,
        )
        .unwrap();

        (
            VideoDecoderSink { inner: sink },
            VideoDecoderSource { inner: source },
        )
    }
    #[cfg(not(target_os = "android"))]
    (VideoDecoderSink {}, VideoDecoderSource {})
}
