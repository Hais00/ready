// SPDX-License-Identifier: GPL-3.0-only
//! Opt-in early-lane timestamp samples, drained without waiting for GPU work.
use crate::profile;
use metal2vulkan_runtime as rt;

const PERIOD_NS: u64 = 250_000_000;

/// The two submit stamps use the runtime's CPU clock. Map them to the shared profile
/// clock by their distance from a current paired clock read, as for calibrated GPU rows.
/// The control and gate durations are separate GPU measurements, not these CPU bounds.
fn anchors(copy: u64, main: u64, host_now: u64, profile_now: u64) -> Option<(u64, u64)> {
    if copy == 0 || copy > main || main > host_now {
        return None;
    }
    let first = profile_now.checked_sub(host_now - copy)?;
    let last = profile_now.checked_sub(host_now - main)?;
    (first != 0).then_some((first, last))
}

fn lane_id(lane: rt::EarlyLane) -> u64 {
    match lane {
        rt::EarlyLane::Off => 0,
        rt::EarlyLane::Main => 1,
        rt::EarlyLane::Beside => 2,
    }
}

#[derive(Default)]
pub(crate) struct TransferClock {
    last: u64,
    paused: bool,
    resume_host: u64,
    undelivered_drops: u64,
    undelivered_rejects: u64,
}

impl TransferClock {
    pub(crate) fn from_marker() -> Option<Self> {
        profile::marker(c"transfer-clock").then(Self::default)
    }

    pub(crate) fn poll(&mut self, device: &rt::Device, final_poll: bool) {
        let first = profile::now();
        if first == 0 {
            self.paused = true;
            self.last = 0;
            return;
        }
        if !final_poll && self.last != 0
            && first.checked_sub(self.last).is_some_and(|elapsed| elapsed < PERIOD_NS)
        {
            return;
        }
        let lane = device.early_lane();
        let drain = (lane == rt::EarlyLane::Beside).then(|| device.drain_early_gate_samples());
        // Sample clocks after taking the completed events. An event completed as we
        // entered the drain may have a newer submit stamp than the poll's first read.
        let clock_start = profile::now();
        let host = rt::host_time();
        let last = profile::now();
        if clock_start == 0 || last == 0 {
            if let Some(drain) = drain {
                self.undelivered_drops = self.undelivered_drops.saturating_add(drain.dropped);
                self.undelivered_rejects = self.undelivered_rejects.saturating_add(drain.samples.len() as u64);
            }
            self.paused = true;
            self.last = 0;
            return;
        }
        if self.paused {
            // Do not publish completed samples from an interval while profiling was paused.
            self.resume_host = host;
            self.paused = false;
        }
        let at = clock_start + last.saturating_sub(clock_start) / 2;
        let start = if self.last == 0 || self.last > at { at } else { self.last };
        self.last = at;
        let mut emitted = 0;
        let mut rejected = std::mem::take(&mut self.undelivered_rejects);
        let mut dropped = std::mem::take(&mut self.undelivered_drops);
        if let Some(drain) = drain {
            dropped = dropped.saturating_add(drain.dropped);
            for sample in drain.samples {
                let converted = if sample.copy_submit_ns >= self.resume_host {
                    anchors(sample.copy_submit_ns, sample.main_submit_ns, host, at)
                } else {
                    None
                };
                if let Some((copy, main)) = converted {
                    profile::record(
                        80, copy, main, sample.timeline_value, sample.bytes,
                        sample.control_ns, sample.wait_ns,
                    );
                    emitted += 1;
                } else {
                    rejected = rejected.saturating_add(1);
                }
            }
        }
        // A drain can report samples completed since an earlier submit, so this is a poll
        // interval and lane/loss indication, not the occurrence interval of its sample rows.
        profile::record(81, start, at, lane_id(lane), emitted, dropped, rejected);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn converts_submit_anchors_and_keeps_equal_stamps_valid() {
        assert_eq!(anchors(900, 950, 1000, 400), Some((300, 350)));
        assert_eq!(anchors(1000, 1000, 1000, 400), Some((400, 400)));
    }

    #[test]
    fn rejects_missing_reversed_future_or_unrepresentable_stamps() {
        assert_eq!(anchors(0, 950, 1000, 400), None);
        assert_eq!(anchors(951, 950, 1000, 400), None);
        assert_eq!(anchors(900, 1001, 1000, 400), None);
        assert_eq!(anchors(600, 950, 1000, 400), None);
        assert_eq!(anchors(599, 950, 1000, 400), None);
    }

    #[test]
    fn lane_values_are_stable() {
        assert_eq!([rt::EarlyLane::Off, rt::EarlyLane::Main, rt::EarlyLane::Beside].map(lane_id), [0, 1, 2]);
    }
}
