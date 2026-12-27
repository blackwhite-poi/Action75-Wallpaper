use serde_json::Value;
use std::{
    cell::OnceCell,
    collections::{HashMap, HashSet},
    ops::{Deref, DerefMut},
};

pub(crate) const ONLINE_ID_LIMIT: usize = 64;

#[derive(Default)]
pub(crate) struct GalleryCatalog {
    rows: Vec<Value>,
    index: OnceCell<Index>,
}

struct Index {
    // Local lookups use the first exact ID. A media checkbox historically
    // matches any supported row for that exact ID, even in a legacy reply.
    exact: HashMap<String, Match>,
    // Only the download catalog treats differently cased IDs as installed.
    aliases: HashSet<String>,
}

struct Match {
    first: usize,
    media: bool,
}

impl From<Vec<Value>> for GalleryCatalog {
    fn from(rows: Vec<Value>) -> Self {
        Self { rows, index: OnceCell::new() }
    }
}

impl Deref for GalleryCatalog {
    type Target = Vec<Value>;
    fn deref(&self) -> &Self::Target {
        &self.rows
    }
}

impl DerefMut for GalleryCatalog {
    fn deref_mut(&mut self) -> &mut Self::Target {
        // Sorting, drag/drop and in-place edits cannot leave behind stale slots.
        self.index.take();
        &mut self.rows
    }
}

impl GalleryCatalog {
    fn index(&self) -> &Index {
        self.index.get_or_init(|| {
            let mut exact = HashMap::with_capacity(self.rows.len());
            let mut aliases = HashSet::new();
            for (i, row) in self.rows.iter().enumerate() {
                #[cfg(test)]
                ROW_READS.with(|reads| reads.set(reads.get() + 1));
                let Some(id) = row["id"].as_str() else { continue };
                if id.bytes().any(|b| b.is_ascii_uppercase()) {
                    aliases.insert(id.to_ascii_lowercase());
                }
                let entry = exact.entry(id.to_owned()).or_insert(Match { first: i, media: false });
                entry.media |= !id.is_empty() && row["supported"] != false
                    && matches!(row["kind"].as_str(), Some("image" | "video"));
            }
            Index { exact, aliases }
        })
    }

    pub fn index_of(&self, id: &str) -> Option<usize> {
        self.index().exact.get(id).map(|entry| entry.first)
    }

    pub fn find(&self, id: &str) -> Option<&Value> {
        self.index_of(id).map(|i| &self.rows[i])
    }

    pub fn has_media(&self, id: &str) -> bool {
        self.index().exact.get(id).is_some_and(|entry| entry.media)
    }

    pub fn contains_online(&self, id: &str) -> bool {
        // The online parser bounds IDs. Fold on the stack so a mixed-case
        // catalog doesn't allocate a temporary String for each card per frame.
        let mut buffer = [0; ONLINE_ID_LIMIT];
        let Some(bytes) = buffer.get_mut(..id.len()) else { return false };
        bytes.copy_from_slice(id.as_bytes());
        bytes.make_ascii_lowercase();
        let key = std::str::from_utf8(bytes).expect("ASCII folding preserves UTF-8");
        let index = self.index();
        index.exact.contains_key(key) || index.aliases.contains(key)
    }
}

#[cfg(test)]
thread_local! { static ROW_READS: std::cell::Cell<usize> = const { std::cell::Cell::new(0) }; }

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn large_library_online_membership_reads_each_catalog_row_once() {
        for n in [52, 4096] {
            let rows: Vec<_> = (0..n).map(|i| json!({"id":format!("item-{i}")})).collect();
            let ids: Vec<_> = (0..128).map(|i| format!("ITEM-{}", n - 26 + i)).collect();
            ROW_READS.with(|reads| reads.set(0));
            let installed = GalleryCatalog::from(rows);
            for _ in 0..4 {
                let found = ids.iter().filter(|id| installed.contains_online(id)).count();
                assert_eq!(found, 26);
                assert_eq!(installed.index_of("item-0"), Some(0));
                assert!(installed.find("ITEM-0").is_none());
                assert!(!installed.has_media("item-0"));
            }
            assert_eq!(ROW_READS.with(|r| r.get()), n);
        }
    }

    #[test]
    fn repeated_ids_and_edits_follow_the_same_rows_as_linear_search() {
        let mut gallery = GalleryCatalog::from(vec![
            json!({"id":"SUN","kind":"native"}),
            json!({"id":"SUN","kind":"image"}),
            json!({"id":"sun","kind":"video","supported":false}),
            json!({"id":"MiXeD","kind":"video"}),
            json!({"id":"é","kind":"image"}),
            json!({"id":"","kind":"image"}),
            json!({"id":42}),
            Value::Null,
        ]);
        for step in 0..32 {
            for id in ["", "SUN", "sun", "Sun", "mixed", "MiXeD", "é", "É", "new", "absent"] {
                let exact = gallery.iter().position(|row| row["id"] == id);
                assert_eq!(gallery.index_of(id), exact);
                assert_eq!(gallery.find(id), exact.map(|i| &gallery[i]));
                assert_eq!(gallery.has_media(id), !id.is_empty() && gallery.iter().any(|row| {
                    row["id"] == id && row["supported"] != false
                        && (row["kind"] == "image" || row["kind"] == "video")
                }));
                assert_eq!(gallery.contains_online(id), gallery.iter().any(|row| {
                    row["id"].as_str().is_some_and(|orig| orig.eq_ignore_ascii_case(id))
                }));
            }
            if step == 9 {
                gallery[0] = json!({"id":"new","kind":"image"});
            } else if step == 18 {
                gallery[2]["supported"] = json!(false);
            } else {
                gallery.rotate_left(1);
            }
        }
        gallery.clear();
        assert!(!gallery.contains_online("sun"));
        assert!(gallery.find("new").is_none());
    }
}
