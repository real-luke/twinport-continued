pub(crate) struct FrameTag(Option<u8>);

impl FrameTag {
    pub(crate) const fn new() -> Self {
        Self(None)
    }

    pub(crate) fn built(&mut self, view: u8) -> bool {
        self.0.replace(view).is_some()
    }

    pub(crate) fn posted(&mut self, token: u64, main: u8) -> (u8, bool) {
        let built = self.0.take();
        if token != 0 {
            return (main, false);
        }
        built.map_or((main, false), |view| (view, true))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn repeated_token_discards_its_built_view_tag() {
        let mut tag = FrameTag::new();
        assert!(!tag.built(1));
        assert_eq!(tag.posted(7, 0), (0, false));
        assert_eq!(tag.posted(0, 0), (0, false));
    }

    #[test]
    fn new_frame_consumes_the_latest_built_view() {
        let mut tag = FrameTag::new();
        assert!(!tag.built(0));
        assert!(tag.built(1));
        assert_eq!(tag.posted(0, 0), (1, true));
        assert_eq!(tag.posted(0, 0), (0, false));
    }

    #[test]
    fn absent_built_frame_uses_main_view() {
        let mut tag = FrameTag::new();
        assert_eq!(tag.posted(0, 0), (0, false));
    }
}
