# src/core/generated — generated replay tables

This directory is the **committed home** of the tables produced by
`tools/gen_tables.py`:

| File | Contents |
|---|---|
| `xit_generated.h` | table counts, step type and `extern` declarations |
| `xit_fw_replay.c` | 186 captured `0x29` firmware block writes |
| `xit_init_replay.c` | 408-step plug-in init sequence, captured sequence bytes and trace-derived delays |
| `xit_terr_tables.c` | terrestrial tune preamble / parameterised tune / postamble (analysis 8.2) |
| `xit_sat_tables.c` | 17-command satellite script and its fixed 9-step postamble (analysis 9.2, BRIEF-CCP10) |
| `xit_pretune_tables.c` | per-band pre-tune demod block, 184 terrestrial + 157 satellite events (BRIEF-CCP3) |
| `xit_startup_tables.c` | 167-event session-open (startup phase) of an app session, replayed with the running sequence (BRIEF-CCP4), plus the same 167 steps with the capture's true (uncapped) delays (BRIEF-CCP6 E1) |

**The tables are committed.** An earlier version of this file said they were
absent on purpose; that described the tree at the moment `REPORT-STEP1.md` was
written. `VERIFY-1.md` gate G12 then committed the five Step 1 files listed
above and closed that deviation, so a reader should treat this directory as the
source of truth for the tables. `xit_pretune_tables.c` is the CCP-3 addition:
its two byte sources are `artifacts/ccp3-pretune-terrestrial.txt` and
`artifacts/ccp3-pretune-satellite.txt`, and every emitted byte must equal them.
The build-time generation path below is retained as a fallback for a tree where
they are missing, not as the normal route.

The build handles both cases (`src/CMakeLists.txt`):

* files present here → they are compiled directly (`-DXIT_GENERATE_TABLES=OFF`,
  and also with the default `AUTO`);
* files absent → `tools/gen_tables.py` runs at configure/build time from the
  committed artifacts in `artifacts/` and the analysis document in `docs/`,
  using only the Python standard library. No pcap and no tshark are involved.

To regenerate the committed tables (then review the diff and commit it):

```sh
python3 tools/gen_tables.py --out src/core/generated \
    --sha256sums artifacts/SHA256SUMS
git add src/core/generated artifacts/SHA256SUMS
```

Every generated file starts with a provenance comment naming its source artifact or
document section and the generator version. Do not edit them by hand; change the
generator or the artifacts instead.

## `xit_terr_tables.c` — the BRIEF-CCP9 XDATA steps

`struct xit_tune_step` used to describe two command forms (0x2b register write,
0x2a register read). The analysis document's §8.2 script also contains two
one-byte XDATA writes (the `0xf424` toggles at preamble steps 17 and 19), and it
used the same `write` verb for them; the generator therefore emitted them as
register writes, which the device refuses with status 0x15 (`CCP8-RESULTS.md`).

As of BRIEF-CCP9:

* `enum xit_tune_op` has the third value `XIT_TUNE_XDATA = 2`, emitted as
  `cmd 0x01` WRITE_MEM (args `[1][0x02][addr32][byte]`) by `run_step()` through
  the same primitive the run-up uses. A step whose length is not one byte fails
  with `XIT_ERR_ARG`.
* The document now spells those two steps `xdata 0xf424 = 01` / `= 00`, and
  preamble step 16 is the capture's single 7-byte write `61 66 01 38 1e 02 24`
  (it was transcribed with 6 bytes).
* `tools/gen_tables.py` refuses a `write` step outside the register windows
  `{0x03c0, 0x03c8, 0x03cc}`, so an XDATA address cannot silently become a
  register write again.
* `tools/ccp6_deskdiff.py` builds the same `cmd 0x01` expectation for an XDATA
  row, so a re-run of the app-capture alignment covers all 22 preamble steps.

## `xit_sat_tables.c` — the BRIEF-CCP10 satellite postamble

`xit_sat_post_table` is the fixed 9-step tail that follows the 17-step satellite
script in both BS captures (`bs-capture.pcapng`, `bs102-bs161-cs257-bs102`):
`03c8 <- 00 00`, `03c8 <- FE 01`, `03c8 <- 00 00`, `f424 <- 01`, `03c8 <- A9`,
`f424 <- 00`, a discarded 1-byte `03c8` read, `03c8 <- 00 00`, `03c8 <- C3 00`.
As of BRIEF-CCP11 it is exactly the tail of the terrestrial postamble, which now
carries the same two one-byte XDATA toggles bracketing its own `A9` write.

* Source: the second fence of analysis §9.2 (BRIEF-CCP10). It was asserted in the
  document's prose but never emitted, so the satellite replay stopped at the
  script's last step and never sent the tail the captures show.
* Consumer: `tune_satellite_block()` in `src/core/xit_tune.c` runs it with the
  same `run_table()` call as the terrestrial postamble, no frequency field; both
  satellite entry points share that body.
* `tools/ccp6_deskdiff.py` adds it as the `satpost` segment (9 frames) after
  `sattune`, so a re-run of the BS alignment no longer reports the captured tail
  as gaps.

## `xit_startup_tables.c` — the CCP-4 session-open table

The newest table is the **167-event session-open (startup phase)** captured from
an application session, `artifacts/ccp4-startup-app.txt` (OUT frames 0–166 of
`pcaps/xit_square_start_app_watch_5minutes.pcapng`, ending just before the CCP-3
pre-tune block). Its byte source of truth is that artifact and nothing else.

* `struct xit_startup_step {cmd, args_len, delay_ms, args}` deliberately has **no
  `seq` field**: the capture's sequence bytes belong to another session, so the
  replay reframes every command with the device's **running** sequence (the same
  path `xit_replay_init()` takes when `exact_seq` is 0). Each `args` array holds
  the captured frame bytes 4..len-2 verbatim; `xit_replay_startup()` sends them
  as they are, requires response status 0, and discards every response payload.
* The two deliveries to XDATA `0x4900` (steps 104 and 163; 24 args bytes each,
  an 18-byte payload) are session-specific and knowingly stale; they are replayed
  verbatim on purpose — the experiment tests whether the *flow* of the phase, not
  the validity of its data, is what gates the first post-init `0x2b`
  (CCP4-ANALYSIS §3–§5).
* Composition asserted by the generator: 66 `READ_MEM` (0x00), 39 `WRITE_MEM`
  (0x01), 48 `READ_SP1` (0x04), 7 × 0x33, 3 × 0x34, 2 × 0x35, 2 × 0x37; anchors
  at step 0 (`READ_MEM 0x496d`), steps 115–121 (band select `d8c5, d8c4,
  d8c3=00, d8b0, d8b1, d8af=00, d8af=01`) and step 166 (`WRITE_MEM 0xdab0 ←
  00`); every delay inside 0–250 ms. A disagreement fails generation.
* Runner entry point: `xit_runner --session-open` (after the init replay, before
  band select). Without the flag nothing changes.

## `xit_startup_table_fulldelay` — the CCP-6 E1 true-pacing table

`xit_startup_tables.c` also carries the **full-delay** variant of that phase,
selected by `xit_replay_policy.startup_full_delays` (`xit_runner
--startup-full-delays`, meaningful only with `--session-open`).

* Delay source of truth: `artifacts/ccp6-startup-fulldelay.txt`, the verified
  true-delay extraction of the same app capture (BRIEF-CCP6-E1 amendment). The
  generator does not recompute the delays from the pcap or the document; it reads
  that artifact and cross-checks it against the capped one.
* The cross-check is what makes the experiment single-variable: 167 steps, and
  `(cmd, args)` byte-identical to `xit_startup_table` step for step (both tables
  even point at the same `startup_args_N` arrays, so no payload byte is
  duplicated), with exactly the three steps the CCP-4 artifact capped at 250 ms
  repaced — 1 = 5009 ms, 157 = 551 ms, 160 = 631 ms — and the other 164 delays
  equal. The D1→D2 window (steps 105–163) then sums 1,781 ms instead of 1,099 ms,
  and the whole profile 6,898 ms instead of 1,457 ms. A disagreement fails
  generation.
* Nothing caps the values at replay time: `xit_replay_startup()` hands each
  `delay_ms` to the transport as written, so the 250 ms figure was a property of
  the CCP-4 artifact, not of the replay path (`tests/test_startup.c` asserts the
  uncapped sum through the fake backend's delay recorder).
* Tests (`tests/test_startup.c`, `startup_fulldelay_*` cases): the whole
  167-value profile, the three repaced steps, both window sums and both totals are
  pinned, and the two profiles are shown to emit byte-identical frames through the
  fake backend.

## `tuneconv/` — the BRIEF-CCP7 tune-span card conversation

A separate directory, because this table belongs to a separate generator and the
five tables above (and `xit_generated.h`) are deliberately untouched by CCP-7:

| File | Contents |
|---|---|
| `tuneconv/xit_tuneconv_tables.c` | the conversation the vendor application performs inside the tune span, 53 terrestrial + 35 satellite frames, replayed verbatim |
| `tuneconv/xit_tuneconv_generated.h` | its counts, its two insert indices (79 for both bands) and the `extern` declarations |

* Generator: `python3 tools/ccp7_extract.py` (project root as the working
  directory). It reads the two captures through `tools/ccp6_deskdiff.py`'s own
  decoding, derives the segment and its insert index from the deskdiff alignment
  and writes `artifacts/ccp7-tuneconv-terrestrial.txt`,
  `artifacts/ccp7-tuneconv-satellite.txt` and the two files above. It also
  asserts the counts the brief states (53/11, 35/5, insert 79, 184/157 pre-tune
  steps) and refuses to write on drift; `--check` writes nothing and exits 1 if
  the committed copies would change.
* The rows carry no sequence byte: like the CCP-4 session-open table the
  conversation is reframed with the device's running sequence, and the captured
  read-out values stay in the artifacts as evidence.
* Consumer: `xit_tuneconv_run()` in `src/core/xit_tuneconv.c`, reached only from
  `xit_tune_params_conv()` with `XIT_TUNE_CONV_TERR` / `XIT_TUNE_CONV_BS`, i.e.
  only behind the band-matched `--tune-conv` / `--tune-conv-bs` runner flags.
* `artifacts/SHA256SUMS` does not list the four new files yet: the two artifacts
  are appended by hand after regeneration, exactly as the CCP-3/4/6 additions
  were (the manifest's own note says the generator only covers the Step-1 set).

## `xit_pretune_delay_tables.c` — the BRIEF-CCP8 pre-tune pacing table

A third standalone generated file, for the same reason as `tuneconv/`: the five
Step-1 tables and `xit_generated.h` are untouched by CCP-8.

| File | Contents |
|---|---|
| `xit_pretune_delay_tables.c` | the captured per-step pre-tune pacing: two `static const uint16_t` profiles, 184 terrestrial + 157 satellite, where `delay[i]` is the wait **before** pre-tune step `i` |

* Generator: `python3 tools/ccp8_extract.py` (project root as the working
  directory). It reads the two tune captures through `tools/ccp6_deskdiff.py`'s
  own decoding and alignment (imported, not copied), derives every step's
  timestamp gap, and applies the BRIEF-CCP8 rule: `delay[i] = round(gap_ms)` when
  the gap from step `i-1`'s OUT to step `i`'s OUT is above 1.0 ms **and** no
  substantive (non-zero-length) command-channel OUT frame lies between the two
  labelled steps, otherwise 0; `delay[0] = 0`. The substantive-between clause
  zeroes step 80 in both bands, where the CCP-7 conversation sits.
* Source of truth: `pcaps/xit_square_start_app_watch_5minutes.pcapng` (isdbt)
  and `pcaps/bs-capture.pcapng` (isdbs). The expected non-zero entries are
  carried as assertions: terrestrial `2=21, 3=21, 21=5, 22=2, 23=2, 40=1,
  42=11, 47=2, 87=1, 170=1` (67 ms, 10 waits), satellite `2=20, 3=21, 21=5,
  22=2, 23=2, 40=1, 42=11, 47=2` (64 ms, 8 waits). A drift fails generation.
* Human-readable dump: `artifacts/ccp8-pretune-delays.txt` (the non-zero entries
  per band). `python3 tools/ccp8_extract.py --check` writes nothing and exits 1
  if either committed file would change.
* Consumer: `xit_pretune_delay_table()` (`src/core/include/xit/xit_pretune_delay.h`)
  and the CCP-8 tune entry point `xit_tune_params_conv_delays()`, reached only
  from the runner's `--pretune-delays` flag (inert without `--session-open`). With
  the policy off the tune path makes no delay call at all; with it on, the waits
  are applied inside `tune_pretune_range()` on the table-global index, so the
  CCP-7 split ranges compose correctly and the conversation segment gets none.
* `artifacts/SHA256SUMS` is unchanged: neither new file is in it, and the
  manifest's own note says its writer only covers the Step-1 set.