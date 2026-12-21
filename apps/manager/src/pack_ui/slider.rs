use serde_json::Value;

fn places(n: f64) -> Option<usize> {
    (0..=12).find(|&p| {
        let ticks = n * 10_f64.powi(p as i32);
        (ticks - ticks.round()).abs() < 1e-8 && (n == 0. || ticks.round() != 0.)
    })
}

// Some older packs declare a default or end point between ticks. Refine
// their decimal grid just enough to keep every original tick and both
// landmarks reachable. Never change the pack or quantize a stored value here.
pub(super) fn edit_step(control: &Value, min: f64, max: f64, step: f64) -> f64 {
    let default = control["default"].as_f64().unwrap_or(min);
    let aligned = |n: f64| {
        let ticks = (n - min) / step;
        (ticks - ticks.round()).abs() < 1e-8
    };
    if aligned(max) && aligned(default) {
        return step;
    }
    let Some(digits) = [min, max, default, step]
        .into_iter()
        .try_fold(0, |acc: usize, n| places(n).map(|d| acc.max(d)))
    else {
        return step;
    };
    let scale = 10_f64.powi(digits as i32);
    if max.abs().max(min.abs()) * scale >= 4.5e15 || !(min..=max).contains(&default) {
        return step;
    }
    let mut grid = (step * scale).round() as u64;
    for n in [max, default] {
        let mut rest = ((n - min) * scale).round() as u64;
        while rest != 0 {
            (grid, rest) = (rest, grid % rest);
        }
    }
    if grid == 0 { step } else { grid as f64 / scale }
}

pub(super) fn percent(value: f64, step: f64) -> String {
    let precision = places(step).unwrap_or(8);
    let text = format!("{value:.precision$}");
    let text = if precision > 0 {
        text.trim_end_matches('0').trim_end_matches('.')
    } else {
        &text
    };
    format!("{text}%")
}

pub(super) fn label(control: &Value, number: f64, min: f64, max: f64, step: f64) -> String {
    let unit = control["unit"].as_str().unwrap_or("");
    let normalized = min == 0. && max == 1. && (control["appearance"] == "opacity" || unit == "%");
    let (display, origin, spacing, unit) = if normalized {
        (number * 100., 0., step * 100., "%")
    } else {
        (number, min, step, unit)
    };
    let digits = places(origin)
        .unwrap_or(12)
        .max(places(spacing).unwrap_or(12));
    if unit == "%" && (normalized || places(origin) == Some(0)) {
        return percent(display, spacing);
    }
    let digits = if digits == 0 { digits } else { digits.max(2) };
    if action75_manager::i18n::english() && unit != "%"
        && let Some(en) = action75_manager::i18n::authored(control, "unitEn")
    {
        return format!("{display:.digits$} {en}");
    }
    if action75_manager::i18n::english() && !unit.is_ascii() {
        let translated = action75_manager::i18n::tr(unit);
        if translated != unit {
            return format!("{display:.digits$} {}", translated.trim());
        }
    }
    format!("{display:.digits$}{unit}")
}

// Snap relative to the schema's minimum, including integer playback intervals.
// Remove binary roundoff on decimal grids only when committing a real edit.
pub(super) fn canonical(number: f64, min: f64, max: f64, step: f64) -> f64 {
    let ticks = ((number.clamp(min, max) - min) / step).round();
    let mut snapped = min + ticks * step;
    if let (Some(a), Some(b)) = (places(min), places(step)) {
        let scale = 10_f64.powi(a.max(b) as i32);
        if snapped.abs() * scale < 9e15 {
            snapped = (snapped * scale).round() / scale;
        }
    }
    snapped.clamp(min, max)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn legacy_grid_keeps_default_and_maximum_reachable() {
        for (min, max, step, default, expected) in [
            (0.02, 3.0, 0.05, 0.15, 0.01),
            (0.05, 8.0, 0.1, 1.1, 0.05),
            (0., 1.5, 0.05, 0.78, 0.01),
            (-0.25, 0.75, 0.1, 0.05, 0.1),
        ] {
            let grid = edit_step(&json!({"default": default}), min, max, step);
            assert_eq!(grid, expected);
            for value in [min, default, max] {
                assert_eq!(canonical(value, min, max, grid), value);
            }
        }
    }

    #[test]
    fn decimal_origin_and_normalized_percent_keep_their_own_precision() {
        for (control, min, max, step, value, expected) in [
            (json!({"unit":"秒"}), 0.125, 3.125, 1., 1.125, "1.125秒"),
            (
                json!({"appearance":"opacity"}),
                0.,
                1.,
                0.001,
                0.723,
                "72.3%",
            ),
            (json!({"unit":"%"}), 0., 1., 0.01, 0.76, "76%"),
            (json!({"unit":"%"}), 0., 100., 1., 76., "76%"),
            (json!({}), 0., 1., 0.01, 0.76, "0.76"),
            (json!({"unit":"×"}), -0.05, 0.95, 0.1, 0.15, "0.15×"),
        ] {
            assert_eq!(label(&control, value, min, max, step), expected);
            assert_eq!(canonical(value, min, max, step), value);
        }
        assert_eq!(canonical(0.32, 0.05, 1.05, 0.1), 0.35);
        assert_eq!(canonical(6., 1., 10., 3.), 7.);
    }
}
