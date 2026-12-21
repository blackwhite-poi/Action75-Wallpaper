//! Everything related to text, fonts, text layout, cursors etc.

pub mod cursor;
/// Optional host transformation before sizing, wrapping and cache lookup.
pub static BEFORE_LAYOUT: std::sync::OnceLock<fn(&mut LayoutJob)> = std::sync::OnceLock::new();
mod font;
mod fonts;
mod text_layout;
mod text_layout_types;

/// One `\t` character is this many spaces wide.
pub const TAB_SIZE: usize = 4;

pub use {
    fonts::{
        FontData, FontDefinitions, FontFamily, FontId, FontInsert, FontPriority, FontTweak, Fonts,
        FontsImpl, FontsView, InsertFontFamily,
    },
    text_layout::*,
    text_layout_types::*,
};

/// Suggested character to use to replace those in password text fields.
pub const PASSWORD_REPLACEMENT_CHAR: char = '•';
