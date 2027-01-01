//! Timing helpers for controller look and camera collision recovery.

/// The guest can defer a turn until elapsed time exceeds its look minimum.
/// Lower that threshold for native frame rates while preserving elapsed-time
/// integration and leaving a small minimum to bound command traffic.
#[no_mangle]
pub extern "C" fn dark_controller_look_minimum(requested: f64, clock_scale: f32) -> f64 {
    if !requested.is_finite()
        || requested <= 0.0
        || !clock_scale.is_finite()
        || clock_scale <= 0.0
    {
        return requested;
    }
    requested.min(f64::from(clock_scale) / 480.0)
}

/// The retail camera removes its collision grace after 0.5 seconds. Contract
/// the previous offset continuously during that grace, before the cap returns;
/// the caller still runs the original camera ray and vertical constraints.
#[no_mangle]
pub extern "C" fn dark_movement_camera_lag_limit(previous: f32, ordinary: f32, dt: f32) -> f32 {
    if !previous.is_finite()
        || !ordinary.is_finite()
        || !dt.is_finite()
        || ordinary < 0.0
        || dt <= 0.0
        || dt > 0.1
        || previous <= ordinary
    {
        return ordinary;
    }
    let excess = (previous - ordinary) * (-12.0 * dt).exp();
    ordinary + if excess < 0.05 { 0.0 } else { excess }
}

// Keep the layout in sync with MouseHistory in native/input.h. A slot
// shorter than the 125 us report period of an 8 kHz mouse accommodates
// irregular arrivals. Both ends of a 16 ms window may be partial slots.
const WINDOW_US: u64 = 16_000;
const SLOT_US: u64 = 50;
const SLOTS: usize = (WINDOW_US / SLOT_US) as usize + 1;
const MOUSE_LIMIT: i64 = 1 << 52;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct MouseSample {
    us: u64,
    x: i64,
    y: i64,
}

#[repr(C)]
pub struct MouseRemainder {
    x: i64,
    y: i64,
    active: bool,
}

// Retain the first timestamp within a slot. A later report must not
// restart the release of counts that have already begun to move.
#[no_mangle]
pub extern "C" fn dark_mouse_report_us(
    samples: &mut [MouseSample; SLOTS],
    now: u64,
    dx: i32,
    dy: i32,
) {
    let slot = now / SLOT_US;
    let bin = &mut samples[(slot % SLOTS as u64) as usize];
    if (bin.x == 0 && bin.y == 0) || bin.us / SLOT_US != slot {
        *bin = MouseSample {
            us: now,
            x: i64::from(dx),
            y: i64::from(dy),
        };
    } else {
        bin.x = (bin.x + i64::from(dx)).clamp(-MOUSE_LIMIT, MOUSE_LIMIT);
        bin.y = (bin.y + i64::from(dy)).clamp(-MOUSE_LIMIT, MOUSE_LIMIT);
    }
}

// Each report releases its signed counts uniformly over 16 ms. Compute
// the remaining motion once from the original timestamps so rounding
// never accumulates across calls. Opposite reports can temporarily
// cancel without having finished their individual contributions.
#[no_mangle]
pub extern "C" fn dark_mouse_remainder_us(
    samples: &[MouseSample; SLOTS],
    now: u64,
) -> MouseRemainder {
    // At most 321 bins of 2^52 counts per axis, weighted by up to 16000.
    // Only the intermediate sum needs more than 64 bits.
    let (mut x, mut y) = (0_i128, 0_i128);
    let mut active = false;
    for sample in samples {
        let age = now.saturating_sub(sample.us);
        if age >= WINDOW_US || (sample.x == 0 && sample.y == 0) {
            continue;
        }
        active = true;
        let remaining = i128::from(WINDOW_US - age);
        x += i128::from(sample.x) * remaining;
        y += i128::from(sample.y) * remaining;
    }
    MouseRemainder {
        x: (x / i128::from(WINDOW_US)) as i64,
        y: (y / i128::from(WINDOW_US)) as i64,
        active,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mouse_reversal_preserves_motion_after_a_zero_remainder() {
        let mut history = [MouseSample::default(); SLOTS];
        dark_mouse_report_us(&mut history, 32_000, 200, -8);
        dark_mouse_report_us(&mut history, 40_000, -100, 4);
        for (now, x, y) in [
            (40, 0, 0),
            (44, -25, 1),
            (48, -50, 2),
            (52, -25, 1),
            (56, 0, 0),
        ] {
            let due = dark_mouse_remainder_us(&history, now * 1000);
            assert_eq!((due.x, due.y), (x, y));
            assert_eq!(due.active, now < 56);
        }
        assert!(!dark_mouse_remainder_us(&[MouseSample::default(); SLOTS], 0).active);
    }

    #[test]
    fn mouse_release_uses_submillisecond_report_times_and_both_partial_slots() {
        let mut history = [MouseSample::default(); SLOTS];
        dark_mouse_report_us(&mut history, 49, 16_000, -16_000);
        let first = dark_mouse_remainder_us(&history, 174);
        assert_eq!((first.x, first.y), (15_875, -15_875));
        dark_mouse_report_us(&mut history, 16_000, -16_000, 16_000);
        let overlap = dark_mouse_remainder_us(&history, 16_025);
        assert_eq!((overlap.x, overlap.y), (-15_951, 15_951));
        let last = dark_mouse_remainder_us(&history, 31_999);
        assert_eq!((last.x, last.y), (-1, 1));
        assert!(last.active);
        assert!(!dark_mouse_remainder_us(&history, 32_000).active);
    }

    #[test]
    fn mouse_reports_within_a_millisecond_can_turn_before_cancelling() {
        let mut history = [MouseSample::default(); SLOTS];
        dark_mouse_report_us(&mut history, 125, 128, -128);
        dark_mouse_report_us(&mut history, 875, -128, 128);
        let due = dark_mouse_remainder_us(&history, 900);
        assert_eq!((due.x, due.y), (-6, 6));
        assert!(due.active);
        assert!(!dark_mouse_remainder_us(&history, 16_875).active);
    }

    #[test]
    fn mouse_burst_keeps_its_first_timestamp_until_slot_reuse() {
        let mut history = [MouseSample::default(); SLOTS];
        for n in 0..1024 {
            dark_mouse_report_us(&mut history, n * 50 / 1024, 4, -7);
        }
        let due = dark_mouse_remainder_us(&history, 8000);
        assert_eq!((due.x, due.y), (2048, -3584));
        assert!(!dark_mouse_remainder_us(&history, 16_000).active);
        dark_mouse_report_us(&mut history, 16_050, -5, 7);
        let fresh = dark_mouse_remainder_us(&history, 16_050);
        assert_eq!((fresh.x, fresh.y), (-5, 7));
    }

    #[test]
    fn mouse_window_handles_signed_host_limits_without_overflow() {
        let history = [MouseSample {
            us: 1,
            x: 1_i64 << 52,
            y: -(1_i64 << 52),
        }; SLOTS];
        let due = dark_mouse_remainder_us(&history, 1);
        assert_eq!(due.x, 321_i64 << 52);
        assert_eq!(due.y, -(321_i64 << 52));
    }

    #[test]
    fn uniform_mouse_motion_has_even_steps_between_reports_and_exact_totals() {
        let mut history = [MouseSample::default(); SLOTS];
        let (mut x, mut y) = (0, 0);
        for ms in 0..=2016 {
            let us = ms * 1000;
            if ms < 2000 && ms % 8 == 0 {
                dark_mouse_report_us(&mut history, us, 20, -4);
                x += 20;
                y -= 4;
            }
            let due = dark_mouse_remainder_us(&history, us);
            if (16..2000).contains(&ms) && ms % 4 == 0 {
                assert_eq!(x - due.x, (ms as i64 - 4) * 5 / 2);
                assert_eq!(y - due.y, -(ms as i64 - 4) / 2);
            }
        }
        let due = dark_mouse_remainder_us(&history, 2_016_000);
        assert_eq!((x - due.x, y - due.y), (5000, -1000));
    }

    #[test]
    fn mouse_reversal_and_stalls_preserve_signed_counts() {
        let mut history = [MouseSample::default(); SLOTS];
        dark_mouse_report_us(&mut history, 32_000, -16, 3);
        dark_mouse_report_us(&mut history, 40_000, 16, -3);
        let due = dark_mouse_remainder_us(&history, 44_000);
        assert_eq!((due.x, due.y), (8, -1));
        let due = dark_mouse_remainder_us(&history, 1_000_000);
        assert_eq!((due.x, due.y), (0, 0));
    }

    #[test]
    fn look_updates_survive_frame_clock_jitter_without_removing_the_rate_bound() {
        for fps in [30, 60, 90, 120, 144, 240, 360] {
            for scale in [0.25_f32, 1.0, 4.0] {
                let frame = 1.0 / f64::from(fps);
                let minimum = dark_controller_look_minimum(frame * f64::from(scale), scale);
                assert!(frame * 0.9 * f64::from(scale) > minimum);
                assert!((1.0 / 1000.0) * f64::from(scale) <= minimum);
            }
        }
    }

    #[test]
    fn smaller_authored_look_minima_and_invalid_clocks_are_preserved() {
        assert_eq!(dark_controller_look_minimum(0.0001, 1.0), 0.0001);
        for scale in [f32::NAN, f32::INFINITY, -1.0, 0.0] {
            assert_eq!(dark_controller_look_minimum(0.05, scale), 0.05);
        }
        for requested in [f64::INFINITY, -0.01, 0.0] {
            assert_eq!(dark_controller_look_minimum(requested, 1.0), requested);
        }
        assert!(dark_controller_look_minimum(f64::NAN, 1.0).is_nan());
    }

    #[test]
    fn collision_grace_does_not_end_with_a_full_offset_snap() {
        // The recorded eye jumped ~27 units with <1 unit of body movement.
        let limit = dark_movement_camera_lag_limit(31.0, 4.0, 1.0 / 360.0);
        assert!(limit > 30.0 && limit < 31.0);
        assert_eq!(dark_movement_camera_lag_limit(3.0, 4.0, 1.0 / 360.0), 4.0);
    }

    #[test]
    fn recovery_has_the_same_duration_at_different_frame_rates() {
        for fps in [30, 60, 120, 144, 240, 360] {
            let mut distance = 31.0;
            for _ in 0..fps / 2 {
                let next = dark_movement_camera_lag_limit(distance, 4.0, 1.0 / fps as f32);
                assert!(next >= 4.0 && next <= distance);
                distance = next;
            }
            assert!((distance - (4.0 + 27.0 * (-6.0_f32).exp())).abs() < 0.001);
            for _ in 0..fps {
                distance = dark_movement_camera_lag_limit(distance, 4.0, 1.0 / fps as f32);
            }
            assert_eq!(distance, 4.0);
        }
    }

    #[test]
    fn invalid_history_and_clock_values_keep_the_retail_limit() {
        for previous in [f32::NAN, f32::INFINITY, -1.0, 0.0, 4.0] {
            assert_eq!(dark_movement_camera_lag_limit(previous, 4.0, 0.01), 4.0);
        }
        for dt in [f32::NAN, f32::INFINITY, -0.01, 0.0, 0.101] {
            assert_eq!(dark_movement_camera_lag_limit(31.0, 4.0, dt), 4.0);
        }
    }
}
