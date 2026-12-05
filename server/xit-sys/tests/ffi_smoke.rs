//! Gate S5: the whole ABI chain through the fake backend, from Rust.
//!
//! The geometry is exact because the fake stream is deterministic: 8 transfers
//! of 16,544 bytes are 132,352 bytes = 704 whole 188-byte packets, no carry.
//! Every packet's first byte is repaired to `0x47` by the core. The last line
//! this test prints is the line `PLAN-STEP2.md` gate S5 expects.

use xit_sys::{Band, Status, XitCtx};

const BUFFERS: u32 = 8;
const BUFFER_SIZE: u32 = 16_544;
const READ_CHUNK: usize = 188 * 1024;
const TOTAL_BYTES: usize = BUFFERS as usize * BUFFER_SIZE as usize;
const PACKETS: usize = TOTAL_BYTES / 188;
const SYNC_BYTE: u8 = 0x47;
const S5_LINE: &str = "fake backend: 8 buffers, 132352 bytes, 704 packets, all sync 0x47";

#[test]
fn ffi_smoke() {
    let mut ctx =
        XitCtx::open("fake", Some("buffers=8,size=16544,bps=0")).expect("open the fake backend");

    ctx.init(true).expect("captured init replay");

    // A rejected tune also exercises the copied `xit_last_error` text.
    let error = ctx
        .tune(Band::Terrestrial, 0)
        .expect_err("a zero-frequency tune must be rejected");
    assert_eq!(error.status(), Some(Status::OutOfRange));
    let text = error.message();
    assert!(text.contains("range"), "unexpected error text: {text}");

    ctx.tune(Band::Terrestrial, 473_142_000)
        .expect("tune terrestrial");
    assert_eq!(ctx.lock().expect("lock poll"), 3);

    ctx.stream_start(4, BUFFER_SIZE).expect("start the stream");

    let mut data = Vec::with_capacity(TOTAL_BYTES);
    let mut buf = vec![0u8; READ_CHUNK];
    loop {
        match ctx.stream_read(&mut buf, 5_000) {
            Ok(0) => panic!("read returned 0 with a non-empty buffer"),
            Ok(n) => {
                assert_eq!(n % 188, 0, "read length {n} is not packet aligned");
                data.extend_from_slice(&buf[..n]);
            }
            Err(error) if error.is_cancelled() => break,
            Err(error) => panic!("stream read failed: {error}"),
        }
    }

    assert_eq!(data.len(), TOTAL_BYTES);
    assert_eq!(data.len() % 188, 0);
    assert!(data.iter().step_by(188).all(|&byte| byte == SYNC_BYTE));

    let stats = ctx.stream_stats().expect("stream stats");
    assert_eq!(stats.buffers, u64::from(BUFFERS));
    assert_eq!(stats.bytes, TOTAL_BYTES as u64);
    assert_eq!(stats.fixed, PACKETS as u64);
    assert_eq!(stats.bad, 0);
    assert_eq!(stats.dropped, 0);

    ctx.stream_stop().expect("stop the stream");

    // Card bytes are opaque here: only length and copy semantics are asserted.
    let mut card = [0xEEu8; 64];
    let mut card_len = 13usize;
    ctx.card_read(&mut card, &mut card_len)
        .expect("read the card channel");
    assert_eq!(card_len, 13);
    assert!(card[..card_len].iter().any(|&byte| byte != 0xEE));
    assert!(card[card_len..].iter().all(|&byte| byte == 0xEE));
    ctx.card_write(&[0x01, 0x02, 0x03, 0x04, 0x05])
        .expect("write the card channel");

    println!("{S5_LINE}");
}

#[test]
fn ffi_abi_and_guide_ring_constants() {
    assert_eq!(xit_sys::ABI_VERSION, 13);
    assert_eq!(xit_sys::GUIDE_MAX_EVENTS, 1024);
    assert_eq!(std::mem::size_of::<xit_sys::GuideEventRecord>(), 888);
}
