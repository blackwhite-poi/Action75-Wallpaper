Based on crates.io epaint 0.33.3 with two additions in src/text.
BEFORE_LAYOUT lets the host localize display text before measurement and caching.
FontsView::layout_job_verbatim bypasses it for editable buffers.
On upgrade keep these two hooks and update the Cargo patch and lock together.

The debug clip stroke in src/tessellator.rs explicitly uses an f32 width to
avoid relying on Rust's deprecated floating-point fallback.
