//! Mirror DisplayGuardGeometry.h in physical desktop pixels. The keyboard
//! output is excluded from the rectangle in which the mouse may move.
use serde_json::Value;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Layout {
    Ready,
    Gap,
    Intrusion,
    Overlap,
    Unknown,
}

pub fn excluded(m: &Value) -> bool {
    m["selected"] == true
        && m["primary"] == false
        && m["device"].as_str().is_some_and(|s| !s.trim().is_empty())
        && m["monitorIdentity"]
            .as_str()
            .is_some_and(|s| !s.trim().is_empty())
}

#[derive(Clone, Copy)]
struct Bounds {
    left: i32,
    top: i32,
    right: i32,
    bottom: i32,
}

impl Bounds {
    fn read(m: &Value) -> Option<Self> {
        let coord = |key: &str| i32::try_from(m[key].as_i64()?).ok();
        let left = coord("x")?;
        let top = coord("y")?;
        let right = left.checked_add(coord("width")?)?;
        let bottom = top.checked_add(coord("height")?)?;
        (left < right && top < bottom).then_some(Self {
            left,
            top,
            right,
            bottom,
        })
    }

    fn intersects(self, other: Self) -> bool {
        self.left < other.right
            && other.left < self.right
            && self.top < other.bottom
            && other.top < self.bottom
    }
}

pub fn analyze(monitors: &[Value]) -> Layout {
    if !(2..=32).contains(&monitors.len()) {
        return Layout::Unknown;
    }
    let mut selected = monitors.iter().filter(|m| m["selected"] == true);
    let Some(output) = selected.next() else {
        return Layout::Unknown;
    };
    if selected.next().is_some() || !excluded(output) {
        return Layout::Unknown;
    }
    let Some(target) = Bounds::read(output) else {
        return Layout::Unknown;
    };
    let mut screens = Vec::with_capacity(monitors.len() - 1);
    for monitor in monitors.iter().filter(|m| m["selected"] != true) {
        if monitor["device"] == output["device"]
            || monitor["monitorIdentity"] == output["monitorIdentity"]
        {
            return Layout::Unknown;
        }
        let Some(rect) = Bounds::read(monitor) else {
            return Layout::Unknown;
        };
        screens.push(rect);
    }

    // Exactly one screen was removed from at least two displays.
    let mut envelope = screens[0];
    let mut edges = Vec::with_capacity(2 * screens.len());
    for screen in &screens {
        edges.extend([screen.left, screen.right]);
        envelope.left = envelope.left.min(screen.left);
        envelope.right = envelope.right.max(screen.right);
        envelope.top = envelope.top.min(screen.top);
        envelope.bottom = envelope.bottom.max(screen.bottom);
    }
    if screens.iter().any(|screen| screen.intersects(target)) {
        return Layout::Overlap;
    }
    if envelope.intersects(target) {
        return Layout::Intrusion;
    }

    // Each strip between consecutive x edges has a constant set of screens.
    // Merge their y intervals; summing areas could hide gaps behind overlaps.
    edges.sort_unstable();
    edges.dedup();
    screens.sort_unstable_by_key(|screen| screen.top);
    for strip in edges.windows(2) {
        let mut covered = envelope.top;
        for screen in &screens {
            if screen.left <= strip[0] && screen.right >= strip[1] {
                if screen.top > covered {
                    return Layout::Gap;
                }
                covered = covered.max(screen.bottom);
            }
        }
        if covered < envelope.bottom {
            return Layout::Gap;
        }
    }
    Layout::Ready
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn screen(x: i32, y: i32, width: i32, height: i32) -> Value {
        json!({"x":x,"y":y,"width":width,"height":height})
    }

    fn output(x: i32, y: i32) -> Value {
        json!({"device":"DISPLAY2","monitorIdentity":"keyboard","primary":false,
              "selected":true,"x":x,"y":y,"width":1920,"height":720})
    }

    #[test]
    fn keyboard_above_left_screen_uses_boundary_only_when_needed() {
        let red = screen(0, 0, 2560, 1440);
        let green = screen(2560, -3, 1920, 1800);
        assert_eq!(
            analyze(&[red.clone(), green.clone(), output(-600, -720)]),
            Layout::Intrusion
        );
        assert_eq!(
            analyze(&[red.clone(), green.clone(), output(-600, -723)]),
            Layout::Gap
        );
        assert_eq!(analyze(&[red, green, output(-600, -719)]), Layout::Overlap);
    }

    #[test]
    fn keyboard_can_touch_a_corner_or_an_edge_of_the_desktop() {
        for (x, y) in [(2560, -720), (-1920, -648), (0, 1440), (2560, 0)] {
            assert_eq!(
                analyze(&[screen(0, 0, 2560, 1440), output(x, y)]),
                Layout::Ready
            );
        }
    }

    #[test]
    fn vertically_stacked_screens_can_fill_the_side_of_a_larger_display() {
        let mut monitors = [
            screen(-1920, 720, 1920, 720),
            output(0, -720),
            screen(0, 0, 2560, 1440),
            screen(-1920, 0, 1920, 720),
        ];
        assert_eq!(analyze(&monitors), Layout::Ready);
        monitors[0]["y"] = json!(721);
        assert_eq!(analyze(&monitors), Layout::Gap);
        monitors[0]["y"] = json!(720);
        monitors[3]["width"] = json!(1919);
        assert_eq!(analyze(&monitors), Layout::Gap);
    }

    #[test]
    fn target_between_two_displays_is_an_intrusion_even_when_the_screens_do_not_overlap() {
        let mut monitors = [
            screen(-2560, 0, 2560, 1440),
            output(0, 0),
            screen(1920, 0, 2560, 1440),
        ];
        assert_eq!(analyze(&monitors), Layout::Intrusion);
        monitors[1] = output(0, -720);
        assert_eq!(analyze(&monitors), Layout::Gap);
        monitors[2]["x"] = json!(0);
        assert_eq!(analyze(&monitors), Layout::Ready);
    }

    #[test]
    fn ambiguous_identity_or_invalid_bounds_are_not_layout_advice() {
        let main = screen(0, 0, 2560, 1440);
        assert_eq!(analyze(&[output(0, -720)]), Layout::Unknown);
        assert_eq!(
            analyze(&[main.clone(), output(0, -720), output(0, 1440)]),
            Layout::Unknown
        );
        for (key, value) in [
            ("selected", json!(false)),
            ("primary", json!(true)),
            ("device", json!("")),
            ("monitorIdentity", Value::Null),
            ("y", Value::Null),
            ("x", json!(i32::MAX)),
        ] {
            let mut target = output(0, -720);
            target[key] = value;
            assert_eq!(analyze(&[main.clone(), target]), Layout::Unknown);
        }
        assert_eq!(
            analyze(&[screen(0, 0, 0, 1440), output(0, -720)]),
            Layout::Unknown
        );
        let mut too_many = vec![main; 32];
        too_many.push(output(0, -720));
        assert_eq!(analyze(&too_many), Layout::Unknown);
    }
}
