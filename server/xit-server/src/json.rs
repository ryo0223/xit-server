//! A minimal JSON reader for the persisted stores (FIX5, EPG, CMCUT).
//!
//! The workspace has no third-party crates, and the stores are the only place
//! the server has to read JSON it wrote itself. [`parse`] is the strict form:
//! objects, arrays, strings (with the standard escapes), integers, booleans and
//! null; fractions and exponents are refused, because every ordinary store
//! number is an integer (frequencies, ids, epoch seconds) and a fraction would
//! mean the file is not one this server wrote. The recordings index additionally
//! carries `cm_ranges` in seconds, so its loader uses [`parse_relaxed`], which
//! accepts decimal fractions but has the same object/array/string grammar.
//! A corrupt file is a startup log line and an empty store, never a panic.
//!
//! The parser is depth-limited and never recurses past `MAX_DEPTH`; it reads
//! UTF-8 text that the caller already validated with `fs::read_to_string`.
//!
//! [GUIDELOAD] The parser is linear in the document length. `string` used to
//! re-validate the whole remaining buffer for every character it copied
//! (`std::str::from_utf8(&self.bytes[self.pos..])`): O(n) per character and so
//! O(n^2) per document. A 1.19 MB guide store full of Japanese titles took
//! 237.6 s to parse and looked like a boot hang. `string` now slices the
//! already-validated `&str`, so each character costs O(1).

/// The maximum nesting the parser accepts. The store is three levels deep
/// (root -> targets -> section -> row -> services), so this is generous.
const MAX_DEPTH: usize = 64;

/// One JSON value.
#[derive(Clone, Debug, PartialEq)]
pub enum Value {
    Null,
    Bool(bool),
    /// Every ordinary store number is an integer; `i64` holds frequencies up
    /// to 12.7e9 and epoch seconds without precision loss. `Float` exists only
    /// for the recordings index's `cm_ranges` seconds, read by
    /// [`parse_relaxed`]; the strict [`parse`] never produces one.
    Number(i64),
    Float(f64),
    String(String),
    Array(Vec<Value>),
    Object(Vec<(String, Value)>),
}

impl Value {
    /// The member of an object, or `None` for any other value.
    pub fn get(&self, key: &str) -> Option<&Value> {
        match self {
            Value::Object(members) => members
                .iter()
                .find(|(name, _)| name == key)
                .map(|(_, value)| value),
            _ => None,
        }
    }

    pub fn as_str(&self) -> Option<&str> {
        match self {
            Value::String(text) => Some(text),
            _ => None,
        }
    }

    pub fn as_i64(&self) -> Option<i64> {
        match self {
            Value::Number(number) => Some(*number),
            Value::Float(number) if number.fract() == 0.0 => Some(*number as i64),
            _ => None,
        }
    }

    pub fn as_u64(&self) -> Option<u64> {
        match self {
            Value::Number(number) if *number >= 0 => Some(*number as u64),
            Value::Float(number) if *number >= 0.0 && number.fract() == 0.0 => Some(*number as u64),
            _ => None,
        }
    }

    /// A finite number as `f64`, whether it was written as an integer or a
    /// decimal.
    pub fn as_f64(&self) -> Option<f64> {
        match self {
            Value::Number(number) => Some(*number as f64),
            Value::Float(number) if number.is_finite() => Some(*number),
            _ => None,
        }
    }

    pub fn as_array(&self) -> Option<&[Value]> {
        match self {
            Value::Array(items) => Some(items),
            _ => None,
        }
    }

    pub fn as_object(&self) -> Option<&[(String, Value)]> {
        match self {
            Value::Object(members) => Some(members),
            _ => None,
        }
    }
}

/// Parses one complete JSON document. Trailing whitespace is allowed; anything
/// else after the value is an error. Numbers must be integers.
pub fn parse(text: &str) -> Result<Value, String> {
    parse_with(text, false)
}

/// The recordings-index form: the same grammar, but decimal numbers (the
/// `cm_ranges` seconds) become [`Value::Float`] instead of being refused.
pub fn parse_relaxed(text: &str) -> Result<Value, String> {
    parse_with(text, true)
}

fn parse_with(text: &str, relaxed: bool) -> Result<Value, String> {
    let mut parser = Parser {
        text,
        bytes: text.as_bytes(),
        pos: 0,
        relaxed,
    };
    let value = parser.value(0)?;
    parser.skip_ws();
    if parser.pos != parser.bytes.len() {
        return Err(format!("trailing data at byte {}", parser.pos));
    }
    Ok(value)
}

struct Parser<'a> {
    /// The document as validated UTF-8, for O(1) scalar decoding.
    text: &'a str,
    /// The same bytes, for the byte-oriented number and literal paths.
    bytes: &'a [u8],
    pos: usize,
    /// True in [`parse_relaxed`]: a decimal point is part of the number, not
    /// corruption.
    relaxed: bool,
}

impl Parser<'_> {
    fn skip_ws(&mut self) {
        while self.pos < self.bytes.len() {
            match self.bytes[self.pos] {
                b' ' | b'\t' | b'\n' | b'\r' => self.pos += 1,
                _ => break,
            }
        }
    }

    fn peek(&self) -> Option<u8> {
        self.bytes.get(self.pos).copied()
    }

    fn expect(&mut self, byte: u8) -> Result<(), String> {
        if self.peek() == Some(byte) {
            self.pos += 1;
            Ok(())
        } else {
            Err(format!("expected '{}' at byte {}", byte as char, self.pos))
        }
    }

    fn value(&mut self, depth: usize) -> Result<Value, String> {
        if depth > MAX_DEPTH {
            return Err("nesting too deep".to_string());
        }
        self.skip_ws();
        match self.peek() {
            Some(b'{') => self.object(depth),
            Some(b'[') => self.array(depth),
            Some(b'"') => self.string().map(Value::String),
            Some(b't') => self.literal("true", Value::Bool(true)),
            Some(b'f') => self.literal("false", Value::Bool(false)),
            Some(b'n') => self.literal("null", Value::Null),
            Some(byte) if byte == b'-' || byte.is_ascii_digit() => self.number(),
            Some(byte) => Err(format!("unexpected byte 0x{byte:02x} at {}", self.pos)),
            None => Err("unexpected end of input".to_string()),
        }
    }

    fn literal(&mut self, text: &str, value: Value) -> Result<Value, String> {
        if self.bytes[self.pos..].starts_with(text.as_bytes()) {
            self.pos += text.len();
            Ok(value)
        } else {
            Err(format!("bad literal at byte {}", self.pos))
        }
    }

    fn number(&mut self) -> Result<Value, String> {
        let start = self.pos;
        if self.peek() == Some(b'-') {
            self.pos += 1;
        }
        if self.peek() == Some(b'0')
            && matches!(self.bytes.get(self.pos + 1), Some(byte) if byte.is_ascii_digit())
        {
            return Err(format!("leading zero at byte {start}"));
        }
        let digits = self.pos;
        while matches!(self.peek(), Some(byte) if byte.is_ascii_digit()) {
            self.pos += 1;
        }
        if self.pos == digits {
            return Err(format!("bad number at byte {start}"));
        }
        if matches!(self.peek(), Some(b'.' | b'e' | b'E')) && !self.relaxed {
            return Err(format!("fractional number at byte {start}"));
        }
        if self.relaxed && self.peek() == Some(b'.') {
            self.pos += 1;
            let fraction = self.pos;
            while matches!(self.peek(), Some(byte) if byte.is_ascii_digit()) {
                self.pos += 1;
            }
            if self.pos == fraction {
                return Err(format!("bad fraction at byte {start}"));
            }
        }
        if self.relaxed && matches!(self.peek(), Some(b'e' | b'E')) {
            return Err(format!("exponent not supported at byte {start}"));
        }
        let text = std::str::from_utf8(&self.bytes[start..self.pos])
            .map_err(|_| "bad number encoding".to_string())?;
        if self.relaxed && text.contains('.') {
            return text
                .parse::<f64>()
                .map(Value::Float)
                .map_err(|_| format!("number out of range at byte {start}"));
        }
        text.parse::<i64>()
            .map(Value::Number)
            .map_err(|_| format!("number out of range at byte {start}"))
    }

    fn string(&mut self) -> Result<String, String> {
        self.expect(b'"')?;
        let mut out = String::new();
        loop {
            let byte = self
                .peek()
                .ok_or_else(|| "unterminated string".to_string())?;
            match byte {
                b'"' => {
                    self.pos += 1;
                    return Ok(out);
                }
                b'\\' => {
                    self.pos += 1;
                    let escape = self
                        .peek()
                        .ok_or_else(|| "unterminated escape".to_string())?;
                    self.pos += 1;
                    match escape {
                        b'"' => out.push('"'),
                        b'\\' => out.push('\\'),
                        b'/' => out.push('/'),
                        b'b' => out.push('\u{08}'),
                        b'f' => out.push('\u{0c}'),
                        b'n' => out.push('\n'),
                        b'r' => out.push('\r'),
                        b't' => out.push('\t'),
                        b'u' => out.push(self.unicode_escape()?),
                        other => {
                            return Err(format!("bad escape 0x{other:02x} at {}", self.pos));
                        }
                    }
                }
                0x00..=0x1f => {
                    return Err(format!("raw control byte in string at {}", self.pos));
                }
                _ => {
                    // Copy one UTF-8 scalar. `pos` is always a char boundary
                    // here (we advance by whole characters and by ASCII
                    // bytes), and slicing a `&str` validates only the
                    // boundary, so this is O(1) per character rather than a
                    // re-validation of the whole tail.
                    let rest = self
                        .text
                        .get(self.pos..)
                        .ok_or_else(|| "unterminated string".to_string())?;
                    let character = rest
                        .chars()
                        .next()
                        .ok_or_else(|| "unterminated string".to_string())?;
                    out.push(character);
                    self.pos += character.len_utf8();
                }
            }
        }
    }

    fn hex4(&mut self) -> Result<u32, String> {
        if self.pos + 4 > self.bytes.len() {
            return Err("short \\u escape".to_string());
        }
        let text = std::str::from_utf8(&self.bytes[self.pos..self.pos + 4])
            .map_err(|_| "bad \\u escape".to_string())?;
        let value = u32::from_str_radix(text, 16).map_err(|_| "bad \\u escape".to_string())?;
        self.pos += 4;
        Ok(value)
    }

    fn unicode_escape(&mut self) -> Result<char, String> {
        let first = self.hex4()?;
        if (0xD800..=0xDBFF).contains(&first) {
            // A surrogate pair: the low half must follow.
            if self.peek() != Some(b'\\') {
                return Err("lone high surrogate".to_string());
            }
            self.pos += 1;
            if self.peek() != Some(b'u') {
                return Err("lone high surrogate".to_string());
            }
            self.pos += 1;
            let second = self.hex4()?;
            if !(0xDC00..=0xDFFF).contains(&second) {
                return Err("bad low surrogate".to_string());
            }
            let scalar = 0x10000 + ((first - 0xD800) << 10) + (second - 0xDC00);
            char::from_u32(scalar).ok_or_else(|| "bad surrogate pair".to_string())
        } else {
            char::from_u32(first).ok_or_else(|| "bad \\u scalar".to_string())
        }
    }

    fn array(&mut self, depth: usize) -> Result<Value, String> {
        self.expect(b'[')?;
        let mut items = Vec::new();
        self.skip_ws();
        if self.peek() == Some(b']') {
            self.pos += 1;
            return Ok(Value::Array(items));
        }
        loop {
            items.push(self.value(depth + 1)?);
            self.skip_ws();
            match self.peek() {
                Some(b',') => {
                    self.pos += 1;
                }
                Some(b']') => {
                    self.pos += 1;
                    return Ok(Value::Array(items));
                }
                _ => return Err(format!("expected ',' or ']' at byte {}", self.pos)),
            }
        }
    }

    fn object(&mut self, depth: usize) -> Result<Value, String> {
        self.expect(b'{')?;
        let mut members = Vec::new();
        self.skip_ws();
        if self.peek() == Some(b'}') {
            self.pos += 1;
            return Ok(Value::Object(members));
        }
        loop {
            self.skip_ws();
            let key = self.string()?;
            self.skip_ws();
            self.expect(b':')?;
            let value = self.value(depth + 1)?;
            members.push((key, value));
            self.skip_ws();
            match self.peek() {
                Some(b',') => {
                    self.pos += 1;
                }
                Some(b'}') => {
                    self.pos += 1;
                    return Ok(Value::Object(members));
                }
                _ => return Err(format!("expected ',' or '}}' at byte {}", self.pos)),
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{parse, parse_relaxed, Value};

    #[test]
    fn round_trip_of_the_store_shapes() {
        let text = r#"{"a":1,"b":[true,null,"x\n\"y"],"c":{"d":-3}}"#;
        let value = parse(text).expect("valid JSON");
        assert_eq!(value.get("a").and_then(Value::as_i64), Some(1));
        let array = value.get("b").and_then(Value::as_array).expect("array");
        assert_eq!(array[0], Value::Bool(true));
        assert_eq!(array[1], Value::Null);
        assert_eq!(array[2].as_str(), Some("x\n\"y"));
        assert_eq!(
            value
                .get("c")
                .and_then(|c| c.get("d"))
                .and_then(Value::as_i64),
            Some(-3)
        );
    }

    #[test]
    fn unicode_escapes_and_pairs() {
        let value = parse(r#""\u0041\u00e9\ud83d\ude00""#).expect("valid");
        assert_eq!(value.as_str(), Some("Aé😀"));
    }

    #[test]
    fn malformed_documents_are_refused() {
        for text in [
            "",
            "{",
            "{\"a\":}",
            "[1,]",
            "1.5",
            "1e3",
            "01",
            "\"unterminated",
            "{} trailing",
            "{\"a\":1,}",
            "\"\\u12\"",
        ] {
            assert!(parse(text).is_err(), "{text:?} must be refused");
        }
    }

    #[test]
    fn a_large_multibyte_document_parses_in_bounded_time() {
        // [GUIDELOAD] The 23:49 store put ~480 KB of Japanese text in a 1.19 MB
        // document; the old per-character `from_utf8` of the remaining buffer
        // took 237.6 s on that file. One 1 MiB string is the same shape: it
        // must parse in bounded time (the old code needed minutes here).
        let text = format!("{{\"title\":\"{}\"}}", "番".repeat(350_000));
        let started = std::time::Instant::now();
        let value = parse(&text).expect("valid JSON");
        let elapsed = started.elapsed();
        assert_eq!(
            value
                .get("title")
                .and_then(Value::as_str)
                .map(|text| text.chars().count()),
            Some(350_000)
        );
        assert!(
            elapsed < std::time::Duration::from_secs(2),
            "1 MiB multibyte parse took {elapsed:?}"
        );
    }

    #[test]
    fn the_relaxed_form_accepts_seconds_but_the_strict_form_does_not() {
        let text = r#"{"cm_ranges":[[456.917,561.186],[1,2.5]]}"#;
        assert!(parse(text).is_err());
        let value = parse_relaxed(text).expect("relaxed JSON");
        let ranges = value
            .get("cm_ranges")
            .and_then(Value::as_array)
            .expect("ranges");
        assert_eq!(ranges[0].as_array().unwrap()[0].as_f64(), Some(456.917));
        assert_eq!(ranges[1].as_array().unwrap()[1].as_f64(), Some(2.5));
        assert!(parse_relaxed("1e3").is_err(), "exponents stay refused");
        assert!(parse_relaxed("1.").is_err(), "a bare point is refused");
    }

    #[test]
    fn depth_is_bounded() {
        let deep = "[".repeat(200) + &"]".repeat(200);
        assert!(parse(&deep).is_err());
    }
}
