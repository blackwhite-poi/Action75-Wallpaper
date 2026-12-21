Based on crates.io epaint 0.33.3, unchanged except for two additions in src/text.
BEFORE_LAYOUT lets the host localize display text before measurement and caching.
FontsView::layout_job_verbatim bypasses it for editable buffers.
On upgrade keep these two hooks and update the Cargo patch and lock together.
