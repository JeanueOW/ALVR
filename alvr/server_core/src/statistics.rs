use alvr_common::{HEAD_ID, SlidingWindowAverage};
use alvr_events::{BitrateDirectives, EventType, GraphStatistics, StatisticsSummary};
use alvr_packets::ClientStatistics;
use std::{
    collections::{HashMap, VecDeque},
    time::{Duration, Instant},
};

const FULL_REPORT_INTERVAL: Duration = Duration::from_millis(500);
const EPS_INTERVAL: Duration = Duration::from_micros(1);
// Keep Quest's decoded-image wait in a small safety band (1.0–2.0 ms) before xrWaitFrame pickup:
// low enough to avoid wasting half a refresh in decoder_queue, high enough to absorb Wi-Fi jitter.
const PHASE_TARGET_DECODER_QUEUE_MS: f32 = 1.5;
const PHASE_DEADBAND_LOW_MS: f32 = 1.0;
const PHASE_DEADBAND_HIGH_MS: f32 = 2.0;
const PHASE_EMA_ALPHA: f32 = 0.15;
const PHASE_GAIN: f32 = 0.08;
const PHASE_MAX_DELAY_MS: f64 = 0.20;
const PHASE_MAX_ADVANCE_MS: f64 = 0.15;

pub struct HistoryFrame {
    target_timestamp: Duration,
    tracking_received: Instant,
    frame_present: Instant,
    frame_composed: Instant,
    frame_encoded: Instant,
    video_packet_bytes: usize,
    total_pipeline_latency: Duration,
}

impl Default for HistoryFrame {
    fn default() -> Self {
        let now = Instant::now();
        Self {
            target_timestamp: Duration::ZERO,
            tracking_received: now,
            frame_present: now,
            frame_composed: now,
            frame_encoded: now,
            video_packet_bytes: 0,
            total_pipeline_latency: Duration::ZERO,
        }
    }
}

#[derive(Default, Clone)]
struct BatteryData {
    gauge_value: f32,
    is_plugged: bool,
}

#[derive(Debug, PartialEq, Eq)]
pub enum FramePacing {
    Disabled,
    WaitUntil(Instant),
}

pub struct StatisticsManager {
    history_buffer: VecDeque<HistoryFrame>,
    max_history_size: usize,
    last_full_report_instant: Instant,
    last_frame_present_instant: Instant,
    last_frame_present_interval: Duration,
    video_packets_total: usize,
    video_packets_partial_sum: usize,
    video_bytes_total: usize,
    video_bytes_partial_sum: usize,
    battery_gauges: HashMap<u64, BatteryData>,
    steamvr_pipeline_latency: Duration,
    motion_to_photon_latency_average: SlidingWindowAverage<Duration>,
    last_vsync_time: Instant,
    frame_interval: Duration,
    next_frame_deadline: Option<Instant>,
    smoothed_decoder_queue_ms: Option<f32>,
    last_throughput_directives: BitrateDirectives,
}

impl StatisticsManager {
    // history size used to calculate average total pipeline latency
    pub fn new(
        max_history_size: usize,
        nominal_server_frame_interval: Duration,
        steamvr_pipeline_frames: f32,
    ) -> Self {
        Self {
            history_buffer: VecDeque::new(),
            max_history_size,
            last_full_report_instant: Instant::now(),
            last_frame_present_instant: Instant::now(),
            last_frame_present_interval: Duration::ZERO,
            video_packets_total: 0,
            video_packets_partial_sum: 0,
            video_bytes_total: 0,
            video_bytes_partial_sum: 0,
            battery_gauges: HashMap::new(),
            steamvr_pipeline_latency: Duration::from_secs_f32(
                steamvr_pipeline_frames * nominal_server_frame_interval.as_secs_f32(),
            ),
            motion_to_photon_latency_average: SlidingWindowAverage::new(
                Duration::ZERO,
                max_history_size,
            ),
            last_vsync_time: Instant::now(),
            frame_interval: nominal_server_frame_interval,
            next_frame_deadline: None,
            smoothed_decoder_queue_ms: None,
            last_throughput_directives: BitrateDirectives::default(),
        }
    }

    pub fn report_tracking_received(&mut self, target_timestamp: Duration) {
        if !self
            .history_buffer
            .iter()
            .any(|frame| frame.target_timestamp == target_timestamp)
        {
            self.history_buffer.push_front(HistoryFrame {
                target_timestamp,
                tracking_received: Instant::now(),
                ..Default::default()
            });
        }

        if self.history_buffer.len() > self.max_history_size {
            self.history_buffer.pop_back();
        }
    }

    pub fn report_frame_present(
        &mut self,
        target_timestamp: Duration,
        offset: Duration,
        hold: Duration,
    ) {
        if let Some(frame) = self
            .history_buffer
            .iter_mut()
            .find(|frame| frame.target_timestamp == target_timestamp)
        {
            let now = Instant::now() - offset;

            self.last_frame_present_interval =
                now.saturating_duration_since(self.last_frame_present_instant);
            self.last_frame_present_instant = now;

            frame.frame_present = now - hold;
        }
    }

    pub fn report_frame_composed(&mut self, target_timestamp: Duration, offset: Duration) {
        if let Some(frame) = self
            .history_buffer
            .iter_mut()
            .find(|frame| frame.target_timestamp == target_timestamp)
        {
            frame.frame_composed = Instant::now() - offset;
        }
    }

    // returns encoding interval
    pub fn report_frame_encoded(
        &mut self,
        target_timestamp: Duration,
        bytes_count: usize,
    ) -> Duration {
        self.video_packets_total += 1;
        self.video_packets_partial_sum += 1;
        self.video_bytes_total += bytes_count;
        self.video_bytes_partial_sum += bytes_count;

        if let Some(frame) = self
            .history_buffer
            .iter_mut()
            .find(|frame| frame.target_timestamp == target_timestamp)
        {
            frame.frame_encoded = Instant::now();

            frame.video_packet_bytes = bytes_count;

            frame
                .frame_encoded
                .saturating_duration_since(frame.frame_composed)
        } else {
            Duration::ZERO
        }
    }

    pub fn report_battery(&mut self, device_id: u64, gauge_value: f32, is_plugged: bool) {
        *self.battery_gauges.entry(device_id).or_default() = BatteryData {
            gauge_value,
            is_plugged,
        };
    }

    pub fn report_throughput_stats(&mut self, stats: BitrateDirectives) {
        self.last_throughput_directives = stats;
    }

    // Called every frame. Some statistics are reported once every frame
    // Returns (network latency, game time latency)
    pub fn report_statistics(&mut self, client_stats: ClientStatistics) -> (Duration, Duration) {
        self.motion_to_photon_latency_average
            .submit_sample(client_stats.total_pipeline_latency);

        // Track steady-state client decoder queue wait to phase-lock PC VSync with headset VSync.
        let nominal_s = self.frame_interval.as_secs_f32();
        let actual_s = client_stats.frame_interval.as_secs_f32();
        if nominal_s > 0.0
            && !client_stats.video_decode.is_zero()
            && actual_s > nominal_s * 0.75
            && actual_s < nominal_s * 1.25
        {
            let queue_ms =
                (client_stats.video_decoder_queue.as_secs_f32() * 1000.0).min(nominal_s * 2000.0);
            self.smoothed_decoder_queue_ms = Some(match self.smoothed_decoder_queue_ms {
                Some(prev) => prev + (queue_ms - prev) * PHASE_EMA_ALPHA,
                None => queue_ms,
            });
        }

        if let Some(frame) = self
            .history_buffer
            .iter_mut()
            .find(|frame| frame.target_timestamp == client_stats.target_timestamp)
        {
            frame.total_pipeline_latency = client_stats.total_pipeline_latency;

            let game_time_latency = frame
                .frame_present
                .saturating_duration_since(frame.tracking_received);

            let server_compositor_latency = frame
                .frame_composed
                .saturating_duration_since(frame.frame_present);

            let encoder_latency = frame
                .frame_encoded
                .saturating_duration_since(frame.frame_composed);

            // The network latency cannot be estiamed directly. It is what's left of the total
            // latency after subtracting all other latency intervals. In particular it contains the
            // transport latency of the tracking packet and the interval between the first video
            // packet is sent and the last video packet is received for a specific frame.
            // For safety, use saturating_sub to avoid a crash if for some reason the network
            // latency is miscalculated as negative.
            let network_latency = frame.total_pipeline_latency.saturating_sub(
                game_time_latency
                    + server_compositor_latency
                    + encoder_latency
                    + client_stats.video_decode
                    + client_stats.video_decoder_queue
                    + client_stats.rendering
                    + client_stats.vsync_queue,
            );

            let client_fps =
                1.0 / Duration::max(client_stats.frame_interval, EPS_INTERVAL).as_secs_f32();
            let server_fps =
                1.0 / Duration::max(self.last_frame_present_interval, EPS_INTERVAL).as_secs_f32();

            if self.last_full_report_instant + FULL_REPORT_INTERVAL < Instant::now() {
                self.last_full_report_instant += FULL_REPORT_INTERVAL;

                let interval_secs = FULL_REPORT_INTERVAL.as_secs_f32();

                alvr_events::send_event(EventType::StatisticsSummary(StatisticsSummary {
                    video_packets_total: self.video_packets_total,
                    video_packets_per_sec: (self.video_packets_partial_sum as f32 / interval_secs)
                        as _,
                    video_mbytes_total: (self.video_bytes_total as f32 / 1e6) as usize,
                    video_mbits_per_sec: self.video_bytes_partial_sum as f32 * 8.
                        / 1e6
                        / interval_secs,
                    total_latency_ms: client_stats.total_pipeline_latency.as_secs_f32() * 1000.,
                    network_latency_ms: network_latency.as_secs_f32() * 1000.,
                    encode_latency_ms: encoder_latency.as_secs_f32() * 1000.,
                    decode_latency_ms: client_stats.video_decode.as_secs_f32() * 1000.,
                    client_fps: client_fps as _,
                    server_fps: server_fps as _,
                    battery_hmd: (self
                        .battery_gauges
                        .get(&HEAD_ID)
                        .cloned()
                        .unwrap_or_default()
                        .gauge_value
                        * 100.) as u32,
                    hmd_plugged: self
                        .battery_gauges
                        .get(&HEAD_ID)
                        .cloned()
                        .unwrap_or_default()
                        .is_plugged,
                }));

                self.video_packets_partial_sum = 0;
                self.video_bytes_partial_sum = 0;
            }

            let packet_bits = frame.video_packet_bytes as f32 * 8.0;
            let throughput_bps =
                packet_bits / Duration::max(network_latency, EPS_INTERVAL).as_secs_f32();
            let bitrate_bps = packet_bits
                / Duration::max(self.last_frame_present_interval, EPS_INTERVAL).as_secs_f32();

            // todo: use target timestamp in nanoseconds. the dashboard needs to use the first
            // timestamp as the graph time origin.
            alvr_events::send_event(EventType::GraphStatistics(GraphStatistics {
                total_pipeline_latency_s: client_stats.total_pipeline_latency.as_secs_f32(),
                game_time_s: game_time_latency.as_secs_f32(),
                server_compositor_s: server_compositor_latency.as_secs_f32(),
                encoder_s: encoder_latency.as_secs_f32(),
                network_s: network_latency.as_secs_f32(),
                decoder_s: client_stats.video_decode.as_secs_f32(),
                decoder_queue_s: client_stats.video_decoder_queue.as_secs_f32(),
                client_compositor_s: client_stats.rendering.as_secs_f32(),
                vsync_queue_s: client_stats.vsync_queue.as_secs_f32(),
                client_fps,
                server_fps,
                bitrate_directives: self.last_throughput_directives.clone(),
                throughput_bps,
                bitrate_bps,
            }));

            (network_latency, game_time_latency)
        } else {
            (Duration::ZERO, Duration::ZERO)
        }
    }

    pub fn motion_to_photon_latency_average(&self) -> Duration {
        self.motion_to_photon_latency_average.get_average()
    }

    pub fn tracker_pose_time_offset(&self) -> Duration {
        // This is the opposite of the client's StatisticsManager::tracker_prediction_offset().
        self.steamvr_pipeline_latency
    }

    /// Signed per-frame phase nudge in milliseconds: positive delays PC frame start so decoded
    /// images arrive closer to Quest's xrWaitFrame pickup; negative advances it to avoid slipping
    /// past the VSync deadline.
    pub fn phase_nudge_ms(&self) -> f64 {
        let Some(queue_ms) = self.smoothed_decoder_queue_ms else {
            return 0.0;
        };
        if queue_ms > PHASE_DEADBAND_HIGH_MS {
            f64::from((queue_ms - PHASE_TARGET_DECODER_QUEUE_MS) * PHASE_GAIN)
                .min(PHASE_MAX_DELAY_MS)
        } else if queue_ms < PHASE_DEADBAND_LOW_MS {
            -f64::from((PHASE_TARGET_DECODER_QUEUE_MS - queue_ms) * PHASE_GAIN)
                .min(PHASE_MAX_ADVANCE_MS)
        } else {
            0.0
        }
    }

    pub fn frame_pacing(&mut self, now: Instant, enabled: bool) -> FramePacing {
        if !enabled {
            self.next_frame_deadline = None;
            return FramePacing::Disabled;
        }

        // A late frame starts a new cadence so it can proceed as soon as it is ready.
        let mut deadline = self.next_frame_deadline.unwrap_or(now).max(now);
        if deadline > now {
            let nudge_ms = self.phase_nudge_ms();
            if nudge_ms > 0.0 {
                deadline += Duration::from_secs_f64(nudge_ms / 1000.0);
            } else if nudge_ms < 0.0 {
                let advance = Duration::from_secs_f64((-nudge_ms) / 1000.0);
                deadline = deadline.checked_sub(advance).unwrap_or(now).max(now);
            }
        }
        self.next_frame_deadline = Some(deadline + self.frame_interval);

        FramePacing::WaitUntil(deadline)
    }

    // NB: this call is non-blocking, waiting should be done externally
    pub fn duration_until_next_vsync(&mut self) -> Duration {
        let now = Instant::now();

        // update the last vsync if it's too old
        while self.last_vsync_time + self.frame_interval < now {
            self.last_vsync_time += self.frame_interval;
        }

        (self.last_vsync_time + self.frame_interval).saturating_duration_since(now)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_pacing_preserves_rates_below_refresh_rate() {
        let refresh_interval = Duration::from_secs_f64(1.0 / 120.0);
        for fps in [119, 100, 85, 57, 34, 24] {
            let mut stats = StatisticsManager::new(1, refresh_interval, 0.0);
            let interval = Duration::from_secs_f64(1.0 / f64::from(fps));
            let mut ready = Instant::now();

            for _ in 0..fps {
                assert_eq!(
                    stats.frame_pacing(ready, true),
                    FramePacing::WaitUntil(ready),
                    "unexpected wait at {fps} FPS"
                );
                ready += interval;
            }
        }
    }

    #[test]
    fn frame_pacing_caps_fast_frames_and_recovers_after_a_stall() {
        let interval = Duration::from_secs_f64(1.0 / 120.0);
        let mut stats = StatisticsManager::new(1, interval, 0.0);
        let start = Instant::now();

        assert_eq!(
            stats.frame_pacing(start, true),
            FramePacing::WaitUntil(start)
        );
        for frame in 1..=3 {
            let deadline = start + interval * frame;
            assert_eq!(
                stats.frame_pacing(deadline - interval / 2, true),
                FramePacing::WaitUntil(deadline)
            );
        }

        let late = start + interval * 10 + interval / 2;
        assert_eq!(stats.frame_pacing(late, true), FramePacing::WaitUntil(late));
        assert_eq!(
            stats.frame_pacing(late + interval / 2, true),
            FramePacing::WaitUntil(late + interval)
        );
    }

    #[test]
    fn disabling_frame_pacing_clears_the_deadline() {
        let interval = Duration::from_secs_f64(1.0 / 120.0);
        let mut stats = StatisticsManager::new(1, interval, 0.0);
        let start = Instant::now();
        stats.frame_pacing(start, true);

        let now = start + interval / 2;
        assert_eq!(stats.frame_pacing(now, false), FramePacing::Disabled);
        assert_eq!(stats.frame_pacing(now, true), FramePacing::WaitUntil(now));
    }

    #[test]
    fn phase_lock_nudges_deadline_toward_target_decoder_queue() {
        let interval = Duration::from_secs_f64(1.0 / 120.0);
        let mut stats = StatisticsManager::new(8, interval, 0.0);
        assert_eq!(stats.phase_nudge_ms(), 0.0);

        // Excess decoder queue wait (5.0 ms) -> positive delay nudge (<= 0.20 ms)
        stats.report_statistics(ClientStatistics {
            video_decode: Duration::from_millis(4),
            video_decoder_queue: Duration::from_millis(5),
            frame_interval: interval,
            ..Default::default()
        });
        let delay_nudge = stats.phase_nudge_ms();
        assert!(delay_nudge > 0.0 && delay_nudge <= PHASE_MAX_DELAY_MS);

        let start = Instant::now();
        assert_eq!(
            stats.frame_pacing(start, true),
            FramePacing::WaitUntil(start)
        );
        let FramePacing::WaitUntil(next_deadline) = stats.frame_pacing(start + interval / 2, true)
        else {
            panic!("expected WaitUntil");
        };
        assert!(next_deadline > start + interval);

        // Inside deadband (1.5 ms) -> zero nudge
        let mut deadband_stats = StatisticsManager::new(8, interval, 0.0);
        deadband_stats.report_statistics(ClientStatistics {
            video_decode: Duration::from_millis(4),
            video_decoder_queue: Duration::from_micros(1500),
            frame_interval: interval,
            ..Default::default()
        });
        assert_eq!(deadband_stats.phase_nudge_ms(), 0.0);

        // Too close to VSync cliff (0.2 ms) -> negative advance nudge (>= -0.15 ms)
        let mut advance_stats = StatisticsManager::new(8, interval, 0.0);
        advance_stats.report_statistics(ClientStatistics {
            video_decode: Duration::from_millis(4),
            video_decoder_queue: Duration::from_micros(200),
            frame_interval: interval,
            ..Default::default()
        });
        let adv = advance_stats.phase_nudge_ms();
        assert!((-PHASE_MAX_ADVANCE_MS..0.0).contains(&adv));
    }

    #[test]
    fn generation_hold_only_changes_compositor_time() {
        let mut stats = StatisticsManager::new(1, Duration::from_millis(8), 0.0);
        let ts = Duration::from_secs(1);
        let hold = Duration::from_millis(12);
        stats.report_tracking_received(ts);
        let before = stats.last_frame_present_instant;
        stats.report_frame_present(ts, Duration::ZERO, hold);
        assert_eq!(
            stats.history_buffer[0].frame_present,
            stats.last_frame_present_instant - hold
        );
        assert_eq!(
            stats.last_frame_present_interval,
            stats.last_frame_present_instant - before
        );
    }
}
