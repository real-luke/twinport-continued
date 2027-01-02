use std::collections::VecDeque;

pub(crate) struct FrameTags {
    built: VecDeque<(u8, bool)>,
}

impl FrameTags {
    pub(crate) const fn new() -> Self {
        Self {
            built: VecDeque::new(),
        }
    }

    pub(crate) fn built(&mut self, view: u8, limit: usize) -> bool {
        self.built.push_back((view, true));
        if self.built.len() <= limit {
            return false;
        }
        self.built.pop_front();
        for entry in &mut self.built {
            entry.1 = false;
        }
        true
    }

    pub(crate) fn posted(&mut self, is_new_frame: bool, main: u8) -> Option<(u8, bool)> {
        if !is_new_frame {
            return None;
        }
        Some(self.built.pop_front().unwrap_or((main, false)))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn repeated_frame_does_not_consume_a_new_view_tag() {
        let mut tags = FrameTags::new();
        assert!(!tags.built(1, 4));
        assert_eq!(tags.posted(false, 0), None);
        assert_eq!(tags.posted(true, 0), Some((1, true)));
    }

    #[test]
    fn newly_built_views_are_paired_fifo() {
        let mut tags = FrameTags::new();
        assert!(!tags.built(1, 4));
        assert!(!tags.built(0, 4));
        assert_eq!(tags.posted(true, 0), Some((1, true)));
        assert_eq!(tags.posted(true, 0), Some((0, true)));
    }

    #[test]
    fn overflow_keeps_order_but_invalidates_uncertain_tags() {
        let mut tags = FrameTags::new();
        for view in [1, 0, 1] {
            assert!(!tags.built(view, 3));
        }
        assert!(tags.built(0, 3));
        assert!(tags.built(1, 3));
        assert_eq!(tags.posted(true, 0), Some((1, false)));
        assert_eq!(tags.posted(true, 0), Some((0, false)));
        assert_eq!(tags.posted(true, 0), Some((1, false)));
        assert_eq!(tags.posted(true, 0), Some((0, false)));
    }
}
