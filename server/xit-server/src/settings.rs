//! The persisted server settings: one small JSON document next to the scan
//! store.
//!
//! The document is deliberately tiny: a version and the saved HLS encoder
//! choice. It follows the scan store's persistence pattern (FIX5): written
//! atomically (sibling `.tmp`, `sync_all`, rename), and a missing or corrupt
//! file never fails startup — it is a log line and the defaults.
//!
//! `hls_encoder` is `"software"` (the default) or `"hardware"`. Anything else
//! is a corrupt value and is refused by `Settings::load`; the HTTP handler
//! refuses an unknown value before it reaches this module, so an invalid POST
//! can never be silently coerced to a profile.

use crate::json;
use std::fs;
use std::io::Write as _;
use std::path::{Path, PathBuf};

/// The settings document version.
pub const SETTINGS_VERSION: u64 = 1;

/// The file name used beside the scan store when `--settings-store` is not
/// given.
pub const DEFAULT_FILE_NAME: &str = "xit-settings.json";

/// Which encoder profile the HLS stage should start.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum EncoderSetting {
    /// The current libx264 argument list.
    Software,
    /// The VAAPI hardware upload/deinterlace/encode profile.
    Hardware,
}

impl EncoderSetting {
    /// The default when no settings file exists: the historical profile.
    pub const DEFAULT: Self = Self::Software;

    /// The API/JSON spelling.
    pub fn as_str(self) -> &'static str {
        match self {
            EncoderSetting::Software => "software",
            EncoderSetting::Hardware => "hardware",
        }
    }

    /// Parses exactly the two accepted spellings; no trimming, no case folding,
    /// so a typo is an error rather than a silent fallback.
    pub fn parse(text: &str) -> Option<Self> {
        match text {
            "software" => Some(EncoderSetting::Software),
            "hardware" => Some(EncoderSetting::Hardware),
            _ => None,
        }
    }
}

/// The saved settings document.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Settings {
    pub hls_encoder: EncoderSetting,
}

impl Default for Settings {
    fn default() -> Self {
        Self {
            hls_encoder: EncoderSetting::DEFAULT,
        }
    }
}

impl Settings {
    /// Reads the settings file. A missing file is the defaults; any other
    /// failure (unreadable, malformed JSON, an unknown encoder value) is an
    /// error the caller logs before using the defaults.
    pub fn load(path: &Path) -> Result<Self, String> {
        let text = match fs::read_to_string(path) {
            Ok(text) => text,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                return Ok(Self::default());
            }
            Err(error) => {
                return Err(format!("cannot read {}: {error}", path.display()));
            }
        };
        let value = json::parse(&text)
            .map_err(|error| format!("{} is not valid JSON: {error}", path.display()))?;
        let members = value
            .as_object()
            .ok_or_else(|| format!("{} is not a JSON object", path.display()))?;
        let mut settings = Self::default();
        for (key, value) in members {
            match key.as_str() {
                "version" => {}
                "hls_encoder" => {
                    let text = value.as_str().ok_or_else(|| {
                        format!("{}: hls_encoder is not a string", path.display())
                    })?;
                    settings.hls_encoder = EncoderSetting::parse(text).ok_or_else(|| {
                        format!(
                            "{}: hls_encoder is not \"software\" or \"hardware\"",
                            path.display()
                        )
                    })?;
                }
                // Unknown members are ignored on load so a newer file stays
                // readable here; the write path only ever emits known members.
                _ => {}
            }
        }
        Ok(settings)
    }

    /// Writes the document atomically, exactly like `scan::Store::save`.
    pub fn save(&self, path: &Path) -> std::io::Result<()> {
        let text = self.to_json();
        let file_name = path
            .file_name()
            .and_then(|name| name.to_str())
            .unwrap_or(DEFAULT_FILE_NAME);
        let tmp = path.with_file_name(format!("{file_name}.tmp"));
        {
            let mut file = fs::File::create(&tmp)?;
            file.write_all(text.as_bytes())?;
            file.sync_all()?;
        }
        match fs::rename(&tmp, path) {
            Ok(()) => Ok(()),
            Err(error) => {
                let _ = fs::remove_file(&tmp);
                Err(error)
            }
        }
    }

    /// The compact document, newline terminated.
    pub fn to_json(&self) -> String {
        format!(
            "{{\"version\":{},\"hls_encoder\":\"{}\"}}\n",
            SETTINGS_VERSION,
            self.hls_encoder.as_str()
        )
    }
}

/// The default settings path beside a scan store: `<scan dir>/xit-settings.json`.
pub fn path_beside(scan_store: &Path) -> PathBuf {
    scan_store.with_file_name(DEFAULT_FILE_NAME)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn unique_dir(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!(
            "xit-settings-{}-{name}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|elapsed| elapsed.as_nanos())
                .unwrap_or(0)
        ));
        fs::create_dir_all(&dir).expect("create the settings test directory");
        dir
    }

    #[test]
    fn a_missing_file_is_the_defaults() {
        let dir = unique_dir("missing");
        let path = dir.join("xit-settings.json");
        assert_eq!(Settings::load(&path), Ok(Settings::default()));
        assert!(!path.exists(), "loading does not create the file");
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_round_trip_keeps_the_choice() {
        let dir = unique_dir("roundtrip");
        let path = dir.join("xit-settings.json");
        let saved = Settings {
            hls_encoder: EncoderSetting::Hardware,
        };
        saved.save(&path).expect("save the settings");
        assert_eq!(Settings::load(&path), Ok(saved));
        assert_eq!(
            fs::read_to_string(&path).expect("read the settings"),
            "{\"version\":1,\"hls_encoder\":\"hardware\"}\n"
        );
        assert!(!path.with_file_name("xit-settings.json.tmp").exists());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn an_invalid_value_is_an_error_not_a_default() {
        let dir = unique_dir("invalid");
        for text in [
            "{\"hls_encoder\":\"gpu\"}\n",
            "{\"hls_encoder\":7}\n",
            "{\"hls_encoder\":null}\n",
            "not json\n",
            "[]\n",
        ] {
            let path = dir.join("xit-settings.json");
            fs::write(&path, text).expect("write the corrupt settings");
            assert!(Settings::load(&path).is_err(), "{text:?} must be refused");
        }
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn unknown_members_are_ignored_on_load() {
        let dir = unique_dir("unknown");
        let path = dir.join("xit-settings.json");
        fs::write(
            &path,
            "{\"version\":1,\"hls_encoder\":\"hardware\",\"future\":true}\n",
        )
        .expect("write the settings");
        assert_eq!(
            Settings::load(&path),
            Ok(Settings {
                hls_encoder: EncoderSetting::Hardware
            })
        );
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn the_default_path_is_beside_the_scan_store() {
        assert_eq!(
            path_beside(Path::new("/var/lib/xit/xit-scan-results.json")),
            PathBuf::from("/var/lib/xit/xit-settings.json")
        );
        assert_eq!(
            path_beside(Path::new("xit-scan-results.json")),
            PathBuf::from("xit-settings.json")
        );
    }
}
