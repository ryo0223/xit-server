//! Profile P1: the explicit-PID packet filter (`PLAN-STEP2.md` section 6.3).
//!
//! A `pids` client names up to 32 PIDs; the hub keeps only the whole 188-byte
//! packets whose 13-bit PID is in that set and delivers them **byte-for-byte
//! unchanged**. Nothing else happens here: no PAT/PMT parsing, no service
//! selection, no header rewrite, no continuity-counter fixup, no null-packet
//! insertion, no re-timing (section 6.3's explicit not-done list), and no
//! inspection of any byte beyond the PID field itself.
//!
//! # Decoder-agnostic PID filtering
//!
//! The PID lives in TS header bytes 1 and 2, `((b[1] & 0x1F) << 8) | b[2]`,
//! a field that exists in clear and scrambled streams alike. Byte 3 carries
//! `transport_scrambling_control` and is **never** read here: the profile stage
//! never branches on scrambling state. `packet_pid` is the one place in the
//! server that inspects a packet's bytes, and its comment repeats this rule.
//!
//! # Why the set is a fixed array
//!
//! At most 32 PIDs are accepted (`BRIEF-STEP2-M6.md` amendment A6.2), so the
//! set is a `[u16; 32]` plus a count: `Copy`, no allocation, no map, and a
//! linear membership test over at most 32 values per packet — trivial next to
//! the copy the queue does anyway.

/// Bytes in one MPEG-TS packet.
///
/// The C ring only ever holds whole packets (`PLAN-STEP2.md` section 4.4), and
/// `crate::stream` uses the same size for its queues. The two constants are
/// deliberately separate (this module stays a leaf) and a unit test pins them
/// together, so neither can drift unnoticed.
pub(crate) const PACKET_SIZE: usize = 188;

/// The largest accepted number of list entries, counted as written (A6.2).
pub(crate) const MAX_PIDS: usize = 32;

/// The largest valid 13-bit PID.
pub(crate) const PID_MAX: u16 = 0x1FFF;

/// Why a `pids=` list was refused (`BRIEF-STEP2-M6.md` amendment A6.2).
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum PidListError {
    /// The parameter was present but empty: 400 `missing_pids`.
    Missing,
    /// An entry was unparsable, empty or out of range, or there were more than
    /// `MAX_PIDS` entries: 400 `bad_pid`.
    Bad,
}

/// The parsed, deduplicated set of at most 32 PIDs.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct PidSet {
    pids: [u16; MAX_PIDS],
    count: usize,
}

impl PidSet {
    /// Parses the comma-separated list of a `?pids=` parameter (A6.2).
    ///
    /// 1..=32 entries, each hex (`0x…`) or decimal, value <= `0x1FFF`.
    /// Duplicates are not an error: they collapse into the set, while the 32
    /// cap counts entries *as written*. An empty string is
    /// [`PidListError::Missing`] (the `missing_pids` path), an empty entry —
    /// including a leading, doubled or trailing comma — is
    /// [`PidListError::Bad`]. No entry is trimmed: a space is an unparsable
    /// entry, not something to guess around.
    pub(crate) fn parse(list: &str) -> Result<Self, PidListError> {
        if list.is_empty() {
            return Err(PidListError::Missing);
        }
        let mut set = Self {
            pids: [0u16; MAX_PIDS],
            count: 0,
        };
        for (index, entry) in list.split(',').enumerate() {
            if index == MAX_PIDS {
                return Err(PidListError::Bad);
            }
            let pid = parse_entry(entry).ok_or(PidListError::Bad)?;
            if !set.contains(pid) {
                set.pids[set.count] = pid;
                set.count += 1;
            }
        }
        Ok(set)
    }

    /// True when `pid` was requested.
    pub(crate) fn contains(&self, pid: u16) -> bool {
        self.pids[..self.count].contains(&pid)
    }

    /// True when this whole 188-byte packet's PID is in the set.
    ///
    /// Anything that is not exactly one packet long never passes: the ring only
    /// ever holds whole packets, so a shorter run is not a packet the filter
    /// could judge, and the hub never treats a trailing remainder as filterable
    /// input (it feeds this method whole packets only).
    pub(crate) fn keeps(&self, packet: &[u8]) -> bool {
        packet.len() == PACKET_SIZE && self.contains(packet_pid(packet))
    }
}

/// Parses one list entry: `0x…` hex or plain decimal, value <= `PID_MAX`.
///
/// The hex prefix is exactly lowercase `0x` (A6.2 spells it that way); the hex
/// digits may be either case, so `0x1FFF` is accepted. Parsing goes through
/// `u32` so an over-long value such as `0x1ffffffff` is refused as out of
/// range instead of wrapping into a valid-looking PID.
fn parse_entry(entry: &str) -> Option<u16> {
    let (digits, radix) = match entry.strip_prefix("0x") {
        Some(digits) => (digits, 16),
        None => (entry, 10),
    };
    if digits.is_empty() || !digits.chars().all(|digit| digit.is_digit(radix)) {
        return None;
    }
    let value = u32::from_str_radix(digits, radix).ok()?;
    if value > u32::from(PID_MAX) {
        return None;
    }
    Some(value as u16)
}

/// The 13-bit PID of one whole 188-byte packet: `((b[1] & 0x1F) << 8) | b[2]`.
///
/// **This is the one place the profile stage inspects a packet's bytes, and it
/// reads bytes 1 and 2 only.** The `0x1F` mask drops the three bits above the
/// PID in byte 1 — transport error (`0x80`), payload-unit start (`0x40`) and
/// transport priority (`0x20`) — so such a packet is matched by its PID like
/// any other. Byte 3 and everything after it are never read here: byte 3's
/// bits 6-7 are `transport_scrambling_control`, and no code in this server may
/// branch on them. The filter is decoder-agnostic; whether the input is clear
/// or scrambled is not a fact this code knows or asks for.
fn packet_pid(packet: &[u8]) -> u16 {
    ((u16::from(packet[1]) & 0x1F) << 8) | u16::from(packet[2])
}

#[cfg(test)]
mod tests {
    use super::*;

    /// One hand-built 188-byte packet with PID `pid`; every other byte is
    /// `fill`, so a delivered subset can be compared byte for byte.
    fn packet(pid: u16, fill: u8) -> Vec<u8> {
        let mut packet = vec![fill; PACKET_SIZE];
        packet[0] = 0x47;
        packet[1] = ((pid >> 8) as u8) & 0x1F;
        packet[2] = (pid & 0xFF) as u8;
        packet
    }

    /// The same packet with the three header bits above the PID set: transport
    /// error `0x80`, payload-unit start `0x40`, transport priority `0x20`.
    fn packet_with_header_bits(pid: u16, fill: u8) -> Vec<u8> {
        let mut packet = packet(pid, fill);
        packet[1] |= 0xE0;
        packet
    }

    /// A valid list, or a panic naming the list that was refused.
    fn set(list: &str) -> PidSet {
        PidSet::parse(list).expect("a valid pids list")
    }

    /// The bytes the hub delivers for `data` under `filter`: the whole packets
    /// whose PID is in the set, concatenated unchanged.
    fn filtered(filter: &PidSet, data: &[u8]) -> Vec<u8> {
        let mut out = Vec::new();
        for packet in data.as_chunks::<PACKET_SIZE>().0 {
            if filter.keeps(packet) {
                out.extend_from_slice(packet);
            }
        }
        out
    }

    #[test]
    fn the_filter_keeps_exactly_the_requested_packets_unchanged() {
        let hundred = packet(0x100, 0xA1);
        let eleven = packet(0x111, 0xB2);
        let two_hundred = packet(0x200, 0xC3);
        let mut run = Vec::new();
        for part in [&hundred, &eleven, &two_hundred, &eleven] {
            run.extend_from_slice(part);
        }
        let filter = set("0x100,0x200");
        assert_eq!(packet_pid(&hundred), 0x100);
        assert_eq!(packet_pid(&eleven), 0x111);
        assert_eq!(packet_pid(&two_hundred), 0x200);
        assert!(filter.keeps(&hundred));
        assert!(!filter.keeps(&eleven));
        assert!(filter.keeps(&two_hundred));
        let mut expected = hundred.clone();
        expected.extend_from_slice(&two_hundred);
        assert_eq!(
            filtered(&filter, &run),
            expected,
            "the kept packets are byte-identical and in order"
        );
    }

    #[test]
    fn header_bits_above_the_pid_do_not_change_the_match() {
        let plain = packet(0x111, 0x00);
        let flagged = packet_with_header_bits(0x111, 0x00);
        assert_eq!(flagged[1] & 0xE0, 0xE0, "the three bits really are set");
        assert_eq!(packet_pid(&flagged), 0x111, "the PID extraction masks them");
        let filter = set("0x111");
        assert!(filter.keeps(&plain));
        assert!(filter.keeps(&flagged));
        // A different PID behind the same header bits is still not requested.
        assert!(!filter.keeps(&packet_with_header_bits(0x112, 0x00)));
    }

    #[test]
    fn only_whole_packets_are_filterable() {
        let filter = set("0x100");
        let whole = packet(0x100, 0x00);
        assert!(
            !filter.keeps(&whole[..PACKET_SIZE - 1]),
            "a short run is not a packet"
        );
        assert!(!filter.keeps(&whole[..3]));
        // A trailing remainder is ignored, never matched as a packet.
        let mut run = whole.clone();
        run.extend_from_slice(&[0x47, 0x01, 0x00]);
        assert_eq!(filtered(&filter, &run), whole);
    }

    #[test]
    fn the_entry_grammar_is_strict() {
        assert_eq!(parse_entry("0"), Some(0));
        assert_eq!(parse_entry("0x0"), Some(0));
        assert_eq!(parse_entry("0x100"), Some(0x100));
        assert_eq!(parse_entry("256"), Some(0x100));
        assert_eq!(parse_entry("0x1FFF"), Some(PID_MAX), "uppercase hex digits");
        assert_eq!(parse_entry("8191"), Some(PID_MAX));
        assert_eq!(parse_entry("0x2000"), None, "out of range");
        assert_eq!(parse_entry("8192"), None, "out of range in decimal");
        assert_eq!(parse_entry("0x1ffffffff"), None, "refused, not wrapped");
        assert_eq!(parse_entry("0x"), None, "no digits");
        assert_eq!(parse_entry(""), None);
        assert_eq!(parse_entry("0x1g0"), None);
        assert_eq!(parse_entry("0x-1"), None);
        assert_eq!(parse_entry("+1"), None);
        assert_eq!(parse_entry("1_0"), None);
        assert_eq!(parse_entry(" 0x100"), None, "entries are not trimmed");
        // The prefix is lowercase `0x`; `0X100` is not a decimal number either.
        assert_eq!(parse_entry("0X100"), None);
    }

    #[test]
    fn the_list_uses_hex_and_decimal_and_deduplicates() {
        let filter = set("0x100,256,0x1FFF,8191");
        assert!(filter.contains(0x100));
        assert!(!filter.contains(0x1000));
        assert!(filter.contains(PID_MAX));
        assert!(!filter.contains(0x0FF));
        assert_eq!(
            filter.count, 2,
            "hex and decimal spellings of one PID collapse"
        );
    }

    #[test]
    fn the_cap_counts_entries_as_written() {
        let entries: Vec<String> = (0..MAX_PIDS)
            .map(|index| format!("0x{:x}", 0x100 + index))
            .collect();
        let filter = set(&entries.join(","));
        assert_eq!(filter.count, MAX_PIDS);
        let thirty_three = format!("{},0x100", entries.join(","));
        assert_eq!(
            PidSet::parse(&thirty_three),
            Err(PidListError::Bad),
            "a 33rd entry is refused even when it duplicates an accepted one"
        );
    }

    #[test]
    fn an_empty_list_is_missing_and_an_empty_entry_is_bad() {
        assert_eq!(PidSet::parse(""), Err(PidListError::Missing));
        for list in [",", "0x100,", ",0x100", "0x100,,0x111"] {
            assert_eq!(PidSet::parse(list), Err(PidListError::Bad), "{list:?}");
        }
    }

    #[test]
    fn malformed_entries_are_refused() {
        for list in [
            "0x", "0x1g0", "1_0", " 0x100", "0x100 ", "-1", "0X100", "1e3",
        ] {
            assert_eq!(PidSet::parse(list), Err(PidListError::Bad), "{list:?}");
        }
    }

    #[test]
    fn the_packet_size_is_the_hub_packet_size() {
        assert_eq!(PACKET_SIZE, crate::stream::PACKET_SIZE);
    }
}
