use std::time::Duration;

#[derive(Default)]
pub(super) struct FrameSelector {
    average_depth: f32,
    last_vsync: Option<Duration>,
    last_frame: Duration,
    target: Duration,
    interval_ratio: f32,
    above_refresh: bool,
}

impl FrameSelector {
    // Only decoded frames can be skipped. Keep the codec's reference chain intact.
    pub(super) fn select(
        &mut self,
        timestamps: impl DoubleEndedIterator<Item = Duration> + ExactSizeIterator + Clone,
        timing: Option<(Duration, Duration)>,
        max_depth: f32,
        weight: f32,
    ) -> Option<usize> {
        let first = timestamps.clone().next()?;
        let depth = timestamps.len() as f32;
        self.average_depth += (depth - self.average_depth) * (1.0 - weight);
        // Never discard the only available frame, even after a burst. When average_depth exceeds
        // max_depth by more than one frame, drain the extra backlog immediately and adjust
        // average_depth so the next refresh does not over-drop an already drained queue.
        let fifo = if timestamps.len() > 1 && self.average_depth > max_depth {
            let drop = ((self.average_depth - max_depth).ceil() as usize)
                .max(1)
                .min(timestamps.len() - 1);
            self.average_depth = (self.average_depth - drop as f32).max(1.0);
            drop
        } else {
            0
        };
        let Some((vsync, period)) = timing.filter(|(_, period)| !period.is_zero()) else {
            self.last_vsync = None;
            return Some(fifo);
        };

        let elapsed = vsync.saturating_sub(self.last_vsync.replace(vsync).unwrap_or(vsync));
        if elapsed.is_zero()
            || elapsed > period * 3
            || first <= self.last_frame
            || first - self.last_frame > period * 3
        {
            // An initial estimate of zero would slow the display clock on startup.
            self.average_depth = depth;
            self.last_frame = first;
            self.interval_ratio = 1.0;
            self.above_refresh = false;
        }

        let index = if self.above_refresh {
            // Frame timestamps include a changing prediction offset. Advance on the XR
            // clock, using only time differences and gently correcting for queue drift.
            let drift = (self.average_depth - max_depth).clamp(-1.0, 1.0);
            let step = elapsed.mul_f32(1.0 + 0.08 * drift);
            let newest = timestamps.clone().next_back().unwrap();
            self.target = (self.target + step).clamp(
                first.saturating_sub(period / 2),
                newest.max(first) + period / 2,
            );
            timestamps
                .clone()
                .enumerate()
                .min_by_key(|(_, ts)| ts.abs_diff(self.target))
                .unwrap()
                .0
        } else {
            self.target = timestamps.clone().nth(fifo).unwrap();
            fifo
        };

        // Count every consumed image, including skipped ones. Hysteresis keeps normal
        // streams on the FIFO path when a few frames arrive together.
        for ts in timestamps.take(index + 1) {
            if ts > self.last_frame {
                let ratio = (ts - self.last_frame).div_duration_f32(period);
                self.interval_ratio += 0.05 * (ratio.min(2.0) - self.interval_ratio);
            }
            self.last_frame = ts;
        }
        if self.interval_ratio < 0.94 {
            self.above_refresh = true;
        } else if self.interval_ratio > 0.985 {
            self.above_refresh = false;
        }
        Some(index)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const PERIOD: Duration = Duration::from_millis(8);

    fn tick(i: u32) -> Option<(Duration, Duration)> {
        Some((Duration::from_secs(1) + PERIOD * i, PERIOD))
    }

    #[test]
    fn extra_frames_follow_the_display_clock() {
        let mut selector = FrameSelector::default();
        let mut first = Duration::from_secs(600);
        for i in 0..50 {
            let frames = [first, first + PERIOD / 2];
            let index = selector
                .select(frames.into_iter(), tick(i), 2.0, 0.9)
                .unwrap();
            if i >= 10 {
                assert_eq!(index, 1);
            }
            first += PERIOD / 2 * (1 + index as u32);
        }
        assert!(selector.above_refresh);
        // Resume normal selection after a gap, even with a new timestamp epoch.
        assert_eq!(
            selector.select([PERIOD, PERIOD * 2].into_iter(), tick(100), 2.0, 0.9),
            Some(0)
        );
        assert!(!selector.above_refresh);
    }

    #[test]
    fn normal_streams_keep_fifo_and_never_drop_the_only_image() {
        let mut selector = FrameSelector::default();
        for i in 0..30 {
            let frames = [PERIOD * i, PERIOD * (i + 1)];
            assert_eq!(
                selector.select(frames.into_iter(), tick(i), 2.0, 0.9),
                Some(0)
            );
        }
        assert!(!selector.above_refresh);
        // average_depth rises from 2.0 to 3.0 on a 4-frame burst with max_depth=1.0, so it drains
        // 2 stale frames at once (leaving 1 fresh frame) instead of lingering across refreshes.
        assert_eq!(
            selector.select([PERIOD; 4].into_iter(), None, 1.0, 0.5),
            Some(2)
        );
        // After draining, average_depth is reduced so a normal 1-frame queue does not drop again.
        assert_eq!(
            selector.select([PERIOD].into_iter(), None, 1.0, 0.9),
            Some(0)
        );
        assert_eq!(selector.select(std::iter::empty(), None, 1.0, 0.9), None);
    }
}
