use crate::{
    FOVEATION_CENTER_HISTORY_CAPACITY, FOVEATION_CENTER_QUEUE, FfiFrameGenerationConfig,
    HEAD_POSE_QUEUE,
};
use alvr_common::{settings_schema::Switch, warn};
use alvr_session::{
    FrameGenerationBaseLimit, FrameGenerationFlowScale, FrameGenerationMode, FrameGenerationTarget,
};
use std::{sync::Once, thread, time::Duration};

fn parse_hotkey(input: &str) -> Option<(u32, u32)> {
    if input.trim().is_empty() {
        return Some((0, 0));
    }
    let mut modifiers = 0;
    let mut key = None;
    for part in input.split('+') {
        let token = part.trim().to_ascii_uppercase();
        let modifier = match token.as_str() {
            "CTRL" | "CONTROL" => 1,
            "ALT" => 2,
            "SHIFT" => 4,
            "WIN" => 8,
            _ => 0,
        };
        if modifier != 0 {
            if modifiers & modifier != 0 {
                return None;
            }
            modifiers |= modifier;
        } else if key.is_some() {
            return None;
        } else {
            key = Some(match token.as_str() {
                "SPACE" => 0x20,
                "ENTER" => 0x0d,
                "TAB" => 0x09,
                "ESC" | "ESCAPE" => 0x1b,
                "HOME" => 0x24,
                "END" => 0x23,
                "INSERT" => 0x2d,
                "DELETE" => 0x2e,
                "PAUSE" => 0x13,
                s if s.len() == 1 && s.as_bytes()[0].is_ascii_alphanumeric() => {
                    u32::from(s.as_bytes()[0])
                }
                s => {
                    let digits = s.strip_prefix('F')?;
                    if digits.starts_with('0') {
                        return None;
                    }
                    let number = digits.parse::<u32>().ok()?;
                    if !(1..=24).contains(&number) {
                        return None;
                    }
                    0x70 + number - 1
                }
            });
        }
    }
    Some((key?, modifiers))
}

#[unsafe(export_name = "GetFrameGenerationConfig")]
extern "C" fn get_frame_generation_config() -> FfiFrameGenerationConfig {
    alvr_server_core::with_frame_generation(|config, shortcut| {
        let (key, modifiers) = parse_hotkey(shortcut).unwrap_or_else(|| {
            static WARN: Once = Once::new();
            WARN.call_once(|| warn!("Invalid frame generation hotkey. Try Ctrl+Alt+F."));
            (0, 0)
        });
        let mut result = FfiFrameGenerationConfig {
            toggleKey: key,
            toggleModifiers: modifiers,
            ..Default::default()
        };
        let Some(config) = config else { return result };
        result.enabled = true;
        result.algorithm = config.algorithm as u32;
        match config.mode {
            FrameGenerationMode::Fixed { multiplier } => {
                result.multiplier = multiplier.clamp(1.0, 20.0)
            }
            FrameGenerationMode::Adaptive { target } => {
                result.adaptive = true;
                if let FrameGenerationTarget::Custom(fps) = target {
                    result.targetFps = fps.clamp(10.0, 1000.0);
                }
            }
        }
        if let FrameGenerationFlowScale::Percentage(percent) = config.flow_scale {
            result.flowScale = percent.clamp(25, 100) as f32 / 100.0;
        }
        result.uiDetection = config.ui_detection;
        result.uiThreshold = config.ui_threshold.clamp(0.0, 1.0);
        result.syncInterval = config.output_limit as u32;
        result.maxFrameLatency = config.max_frame_latency.clamp(1, 15);
        result.baseFpsLimit = match config.base_fps_limit {
            FrameGenerationBaseLimit::Off => 0.0,
            FrameGenerationBaseLimit::Auto => -1.0,
            FrameGenerationBaseLimit::Custom(fps) => fps.max(0.0),
        };
        result.queueTarget = config.queue_target.min(2);
        result.gpuQueuedFrames = match config.gpu_queued_frames {
            Switch::Disabled => -1,
            Switch::Enabled(frames) => frames.min(3) as i32,
        };
        result.hdr = config.hdr;
        for (dest, byte) in result.dllPath[..1023]
            .iter_mut()
            .zip(config.lossless_dll_path.trim().bytes())
        {
            *dest = byte as _;
        }
        result
    })
}

#[unsafe(export_name = "ToggleFrameGeneration")]
extern "C" fn toggle_frame_generation() {
    if let Err(err) = thread::Builder::new().spawn(alvr_server_core::toggle_frame_generation) {
        warn!("Could not toggle frame generation: {err}");
    }
}

/// The headset only knows the timestamps of its own tracking samples. Frames with any other one are
/// left out of its latency statistics, which the controller prediction relies on.
fn generated_timestamp(
    samples: impl Iterator<Item = Duration>,
    previous: Duration,
    current: Duration,
    after: Duration,
    phase: f32,
) -> Option<Duration> {
    if current <= previous || !(0.0..=1.0).contains(&phase) {
        return None;
    }
    let desired = previous + (current - previous).mul_f64(f64::from(phase));
    let free = |ts: &Duration| *ts > previous.max(after) && *ts < current;
    samples
        .filter(free)
        .min_by_key(|ts| ts.abs_diff(desired))
        // Every sample in between is lost or already in use
        .or_else(|| Some(desired).filter(free))
}

#[unsafe(export_name = "RegisterGeneratedFrame")]
extern "C" fn register_generated_frame(previous: u64, current: u64, after: u64, phase: f32) -> u64 {
    let previous = Duration::from_nanos(previous);
    let current = Duration::from_nanos(current);
    let mut poses = HEAD_POSE_QUEUE.lock();
    let Some(timestamp) = generated_timestamp(
        poses.iter().map(|(ts, _)| *ts),
        previous,
        current,
        Duration::from_nanos(after),
        phase,
    ) else {
        return 0;
    };
    let pose_at = |time| {
        poses
            .iter()
            .find_map(|(ts, pose)| (*ts == time).then_some(*pose))
    };
    let (Some(start), Some(mut pose)) = (pose_at(previous), pose_at(current)) else {
        return 0;
    };
    // The warp has already turned the previous image to the current orientation.
    pose.position = start.position.lerp(pose.position, phase);
    if let Some(entry) = poses.iter_mut().find(|entry| entry.0 == timestamp) {
        entry.1 = pose;
    } else {
        poses.push_back((timestamp, pose));
        poses.pop_front();
    }
    drop(poses);
    let mut centers = FOVEATION_CENTER_QUEUE.lock();
    if let Some(shifts) = centers
        .iter()
        .rev()
        .find_map(|(ts, shifts)| (*ts == current).then_some(*shifts))
    {
        centers.push_back((timestamp, shifts));
        if centers.len() > FOVEATION_CENTER_HISTORY_CAPACITY {
            centers.pop_front();
        }
    }
    timestamp.as_nanos() as u64
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hotkeys_require_one_key() {
        assert_eq!(parse_hotkey(""), Some((0, 0)));
        assert_eq!(parse_hotkey(" Ctrl+alt + F "), Some((0x46, 3)));
        assert_eq!(parse_hotkey("WIN+shift+f24"), Some((0x87, 12)));
        assert_eq!(parse_hotkey("7"), Some((0x37, 0)));
        assert_eq!(parse_hotkey("Home"), Some((0x24, 0)));
        for input in [
            "Ctrl",
            "Alt++E",
            "ctrl+CTRL+A",
            "A+B",
            "F0",
            "F01",
            "F25",
            "Nope",
        ] {
            assert_eq!(parse_hotkey(input), None);
        }
    }

    #[test]
    fn generated_frames_use_a_free_tracking_sample_between_the_real_ones() {
        let ns = Duration::from_nanos;
        let pick = |after, phase| {
            let samples = [0, 10, 13, 16, 20, 23].map(ns).into_iter();
            generated_timestamp(samples, ns(10), ns(20), ns(after), phase)
        };
        assert_eq!(pick(0, 0.1), Some(ns(13)));
        assert_eq!(pick(0, 0.5), Some(ns(16)));
        assert_eq!(pick(13, 0.3), Some(ns(16)));
        // Without one left, a frame is still better than none
        assert_eq!(pick(16, 0.8), Some(ns(18)));
        assert_eq!(pick(18, 0.8), None);
        assert_eq!(pick(0, 1.0), Some(ns(16)));
    }
}
