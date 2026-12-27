use alvr_common::SlidingWindowAverage;
use alvr_events::BitrateDirectives;
use alvr_session::{BitrateConfig, BitrateMode, settings_schema::Switch};
use std::{
    collections::VecDeque,
    num::NonZeroUsize,
    time::{Duration, Instant},
};

const UPDATE_INTERVAL: Duration = Duration::from_secs(1);

pub struct DynamicEncoderParams {
    pub bitrate_bps: f32,
    pub framerate: f32,
}

// Generated and real frames can arrive in bursts. A single interval is a poor basis for
// the encoder's per-frame bit budget, particularly when the output exceeds the panel rate.
struct GeneratedStreamRate {
    fps: f32,
    previous: f32,
    frames: u32,
    start: Instant,
}

impl GeneratedStreamRate {
    fn new(fps: f32, now: Instant) -> Self {
        Self {
            fps,
            previous: fps,
            frames: 0,
            start: now,
        }
    }

    fn observe(&mut self, now: Instant, threshold: f32) -> bool {
        self.frames += 1;
        let elapsed = now - self.start;
        if elapsed < UPDATE_INTERVAL / 2 {
            return false;
        }

        let measured = (self.frames as f32 / elapsed.as_secs_f32())
            .round()
            .max(1.0);
        self.frames = 0;
        self.start = now;
        let previous = std::mem::replace(&mut self.previous, measured);
        // Respect large rate changes immediately. For smaller ones, require two windows
        // in the same direction and ignore small fluctuations to avoid encoder resets.
        let next = if measured > self.fps * threshold || measured * threshold < self.fps {
            measured
        } else {
            let confirmed = self
                .fps
                .clamp(previous.min(measured), previous.max(measured));
            if (confirmed - self.fps).abs() < self.fps * 0.03 {
                return false;
            }
            confirmed
        };
        self.fps = next;
        true
    }
}

pub struct BitrateManager {
    nominal_frame_interval: Duration,
    frame_interval_average: SlidingWindowAverage<Duration>,
    generated_rate: Option<GeneratedStreamRate>,
    // note: why packet_sizes_bits_history is a queue and not a sliding average? Because some
    // network samples will be dropped but not any packet size sample
    packet_bytes_history: VecDeque<(Duration, usize)>,
    packet_bytes_average: SlidingWindowAverage<f32>,
    network_latency_average: SlidingWindowAverage<Duration>,
    encoder_latency_average: SlidingWindowAverage<Duration>,
    decoder_latency_overstep_count: usize,
    last_frame_instant: Instant,
    last_update_instant: Instant,
    dynamic_decoder_max_bytes_per_frame: f32,
    previous_config: Option<BitrateConfig>,
    update_needed: bool,
}

impl BitrateManager {
    pub fn new(max_history_size: usize, initial_framerate: f32) -> Self {
        Self {
            nominal_frame_interval: Duration::from_secs_f32(1. / initial_framerate),
            frame_interval_average: SlidingWindowAverage::new(
                Duration::from_millis(16),
                max_history_size,
            ),
            generated_rate: None,
            packet_bytes_history: VecDeque::new(),
            packet_bytes_average: SlidingWindowAverage::new(50000.0, max_history_size),
            network_latency_average: SlidingWindowAverage::new(
                Duration::from_millis(5),
                max_history_size,
            ),
            encoder_latency_average: SlidingWindowAverage::new(
                Duration::from_millis(5),
                max_history_size,
            ),
            decoder_latency_overstep_count: 0,
            last_frame_instant: Instant::now(),
            last_update_instant: Instant::now(),
            dynamic_decoder_max_bytes_per_frame: f32::MAX,
            previous_config: None,
            update_needed: true,
        }
    }

    // Note: This is used to calculate the framerate/frame interval. The frame present is the most
    // accurate event for this use.
    pub fn report_frame_present(
        &mut self,
        config: &BitrateConfig,
        generated_stream: bool,
        now: Instant,
    ) {
        let interval = now - self.last_frame_instant;
        self.last_frame_instant = now;

        if generated_stream
            && matches!(config.mode, BitrateMode::ConstantMbps(_))
            && let Some(adapt) = config.adapt_to_framerate.as_option()
        {
            // Constant bitrate otherwise keeps the last reset's rate indefinitely.
            if let Some(rate) = &mut self.generated_rate {
                if interval > Duration::from_millis(100) {
                    *rate = GeneratedStreamRate::new(rate.fps, now);
                } else if rate.observe(now, adapt.framerate_reset_threshold_multiplier) {
                    self.update_needed = true;
                }
            } else {
                let fps = (1.0 / self.nominal_frame_interval.as_secs_f32()).round();
                self.generated_rate = Some(GeneratedStreamRate::new(fps, now));
                self.update_needed = true;
            }
            return;
        }

        if self.generated_rate.take().is_some() {
            self.frame_interval_average =
                SlidingWindowAverage::new(self.nominal_frame_interval, config.history_size);
            self.update_needed = true;
            return;
        }

        if let Some(config) = config.adapt_to_framerate.as_option() {
            let interval_ratio =
                interval.as_secs_f32() / self.frame_interval_average.get_average().as_secs_f32();

            self.frame_interval_average.submit_sample(interval);

            if interval_ratio > config.framerate_reset_threshold_multiplier
                || interval_ratio < 1.0 / config.framerate_reset_threshold_multiplier
            {
                // Clear most of the samples, keep some for stability
                self.frame_interval_average
                    .retain(NonZeroUsize::new(5).unwrap());
                self.update_needed = true;
            }
        }
    }

    pub fn report_frame_encoded(
        &mut self,
        timestamp: Duration,
        encoder_latency: Duration,
        size_bytes: usize,
    ) {
        self.encoder_latency_average.submit_sample(encoder_latency);

        self.packet_bytes_history.push_back((timestamp, size_bytes));
    }

    // decoder_latency is used to learn a suitable maximum bitrate bound to avoid decoder runaway
    // latency
    pub fn report_frame_latencies(
        &mut self,
        config: &BitrateMode,
        timestamp: Duration,
        network_latency: Duration,
        decoder_latency: Duration,
    ) {
        if network_latency.is_zero() {
            return;
        }

        while let Some(&(history_timestamp, size_bytes)) = self.packet_bytes_history.front() {
            if history_timestamp == timestamp {
                self.packet_bytes_average.submit_sample(size_bytes as f32);
                self.network_latency_average.submit_sample(network_latency);

                self.packet_bytes_history.pop_front();

                break;
            } else {
                self.packet_bytes_history.pop_front();
            }
        }

        if let BitrateMode::Adaptive {
            decoder_latency_limiter: Switch::Enabled(config),
            ..
        } = &config
        {
            if decoder_latency > Duration::from_millis(config.max_decoder_latency_ms) {
                self.decoder_latency_overstep_count += 1;

                if self.decoder_latency_overstep_count == config.latency_overstep_frames {
                    self.dynamic_decoder_max_bytes_per_frame = f32::min(
                        self.packet_bytes_average.get_average(),
                        self.dynamic_decoder_max_bytes_per_frame,
                    ) * config
                        .latency_overstep_multiplier;

                    self.update_needed = true;

                    self.decoder_latency_overstep_count = 0;
                }
            } else {
                self.decoder_latency_overstep_count = 0;
            }
        }
    }

    pub fn get_encoder_params(
        &mut self,
        config: &BitrateConfig,
    ) -> Option<(DynamicEncoderParams, BitrateDirectives)> {
        let now = Instant::now();

        if self.previous_config.as_ref() != Some(config) {
            self.previous_config = Some(config.clone());
            // Continue method. Always update bitrate in this case
        } else if !self.update_needed
            && (now < self.last_update_instant + UPDATE_INTERVAL
                || matches!(config.mode, BitrateMode::ConstantMbps(_)))
        {
            return None;
        }

        self.last_update_instant = now;
        self.update_needed = false;

        let framerate = if !config.adapt_to_framerate.enabled() {
            1.0 / self.nominal_frame_interval.as_secs_f32()
        } else if let Some(rate) = &self.generated_rate {
            rate.fps
        } else {
            1.0 / self
                .frame_interval_average
                .get_average()
                .as_secs_f32()
                .min(1.0)
        };

        let mut bitrate_directives = BitrateDirectives::default();

        let bitrate_bps = match &config.mode {
            BitrateMode::ConstantMbps(bitrate_mbps) => *bitrate_mbps as f32 * 1e6,
            BitrateMode::Adaptive {
                saturation_multiplier,
                max_throughput_mbps,
                min_throughput_mbps,
                max_network_latency_ms,
                encoder_latency_limiter,
                decoder_latency_limiter,
            } => {
                let packet_bytes_average = self.packet_bytes_average.get_average();
                let network_latency_average_s =
                    self.network_latency_average.get_average().as_secs_f32();

                let mut throughput_bps =
                    packet_bytes_average * 8.0 * saturation_multiplier / network_latency_average_s;
                bitrate_directives.scaled_calculated_throughput_bps = Some(throughput_bps);

                if decoder_latency_limiter.enabled() {
                    throughput_bps =
                        f32::min(throughput_bps, self.dynamic_decoder_max_bytes_per_frame);
                    bitrate_directives.decoder_latency_limiter_bps =
                        Some(self.dynamic_decoder_max_bytes_per_frame);
                }

                if let Switch::Enabled(max_ms) = max_network_latency_ms {
                    let max_bps =
                        throughput_bps * (*max_ms as f32 / 1000.0) / network_latency_average_s;
                    throughput_bps = f32::min(throughput_bps, max_bps);

                    bitrate_directives.network_latency_limiter_bps = Some(max_bps);
                }

                if let Switch::Enabled(config) = encoder_latency_limiter {
                    // Note: this assumes linear relationship between bitrate and encoder latency
                    // but this may not be the case
                    let saturation = self.encoder_latency_average.get_average().as_secs_f32()
                        / self.nominal_frame_interval.as_secs_f32();
                    let max_bps = throughput_bps * config.max_saturation_multiplier / saturation;
                    bitrate_directives.encoder_latency_limiter_bps = Some(max_bps);

                    if saturation > config.max_saturation_multiplier {
                        throughput_bps = f32::min(throughput_bps, max_bps);
                    }
                }

                if let Switch::Enabled(max) = max_throughput_mbps {
                    let max_bps = *max as f32 * 1e6;
                    throughput_bps = f32::min(throughput_bps, max_bps);

                    bitrate_directives.manual_max_throughput_bps = Some(max_bps);
                }
                if let Switch::Enabled(min) = min_throughput_mbps {
                    let min_bps = *min as f32 * 1e6;
                    throughput_bps = f32::max(throughput_bps, min_bps);

                    bitrate_directives.manual_min_throughput_bps = Some(min_bps);
                }

                // NB: Here we assign the calculated throughput to the requested bitrate. This is
                // crucial for the working of the adaptive bitrate algorithm. The goal is to
                // optimally occupy the available bandwidth, which is when the bitrate corresponds
                // to the throughput.
                throughput_bps
            }
        };

        bitrate_directives.requested_bitrate_bps = bitrate_bps;

        Some((
            DynamicEncoderParams {
                bitrate_bps,
                framerate,
            },
            bitrate_directives,
        ))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alvr_session::BitrateAdaptiveFramerateConfig;

    fn constant_config() -> BitrateConfig {
        BitrateConfig {
            mode: BitrateMode::ConstantMbps(500),
            adapt_to_framerate: Switch::Enabled(BitrateAdaptiveFramerateConfig {
                framerate_reset_threshold_multiplier: 2.0,
            }),
            history_size: 256,
            image_corruption_fix: false,
        }
    }

    #[test]
    fn generated_stream_budgets_for_all_outputs_above_refresh() {
        let mut manager = BitrateManager::new(256, 120.0);
        let config = constant_config();
        let start = Instant::now();
        manager.report_frame_present(&config, true, start);
        let initial = manager.get_encoder_params(&config).unwrap().0;
        assert_eq!(initial.framerate, 120.0);
        for frame in 1..=150 {
            let now = start + Duration::from_secs_f64(frame as f64 / 150.0);
            manager.report_frame_present(&config, true, now);
            if frame < 150 {
                assert!(manager.get_encoder_params(&config).is_none());
            }
        }
        let settled = manager.get_encoder_params(&config).unwrap().0;
        assert_eq!(settled.framerate, 150.0);
        assert_eq!(settled.bitrate_bps, 500e6);

        let restart = start + Duration::from_secs(2);
        manager.report_frame_present(&config, true, restart);
        assert!(manager.get_encoder_params(&config).is_none());
        manager.report_frame_present(&config, false, restart + Duration::from_millis(8));
        let plain = manager.get_encoder_params(&config).unwrap().0;
        assert!((plain.framerate - 120.0).abs() < 0.01);
    }

    #[test]
    fn generated_stream_ignores_one_slow_window_and_respects_disabled_adaptation() {
        let mut manager = BitrateManager::new(256, 120.0);
        let mut config = constant_config();
        let mut now = Instant::now();
        manager.report_frame_present(&config, true, now);
        manager.get_encoder_params(&config).unwrap();
        for fps in [80, 120, 120] {
            for _ in 0..fps / 2 {
                now += Duration::from_secs_f64(1.0 / fps as f64);
                manager.report_frame_present(&config, true, now);
                assert!(manager.get_encoder_params(&config).is_none());
            }
        }
        config.adapt_to_framerate = Switch::Disabled;
        manager.report_frame_present(&config, true, now + Duration::from_millis(6));
        assert!(manager.generated_rate.is_none());
        assert!((manager.get_encoder_params(&config).unwrap().0.framerate - 120.0).abs() < 0.01);
    }
}
