use std::collections::HashMap;

const ADTS_RATES: [u32; 16] = [
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350, 0, 0,
    0,
];

#[derive(Clone, Debug)]
pub struct VideoInfo {
    pub width: u32,
    pub height: u32,
    pub frame_rate_code: u8,
    pub fps: f64,
}

#[derive(Clone, Debug)]
pub struct StreamIds {
    pub program_number: u16,
    pub pmt_pid: u16,
    pub video_pid: u16,
    pub audio_pid: u16,
    pub pcr_pid: u16,
}

#[derive(Clone, Debug)]
pub struct VideoAu {
    pub data: Vec<u8>,
    pub pts: u64,
    pub dts: u64,
    pub is_keyframe: bool,
}

#[derive(Clone, Debug)]
pub struct AudioFrame {
    pub data: Vec<u8>,
    pub pts: u64,
    pub rate: u32,
    pub channels: u8,
    pub profile: u8,
    pub sfi: u8,
}

impl AudioFrame {
    pub fn audio_specific_config(&self) -> [u8; 2] {
        let aot = (self.profile + 1) & 0x1f;
        let sfi = self.sfi & 0x0f;
        let ch = self.channels & 0x0f;
        [
            (aot << 3) | (sfi >> 1),
            ((sfi & 1) << 7) | (ch << 3),
        ]
    }
}

pub enum DemuxEvent {
    Streams(StreamIds),
    VideoInfo(VideoInfo),
    VideoAu(VideoAu),
    AudioFrame(AudioFrame),
}

struct PesAcc {
    buf: Vec<u8>,
    pts: u64,
    dts: u64,
    is_video: bool,
}

pub struct TsDemuxer {
    target_program: Option<u16>,
    pmt_pid: Option<u16>,
    pub program_number: u16,
    pub video_pid: Option<u16>,
    pub audio_pid: Option<u16>,
    pub video_info: Option<VideoInfo>,

    pat_pmts: Vec<(u16, u16)>,
    pmt_streams: HashMap<u16, (u16, Option<u16>, Option<u16>, u16)>,

    rem: Vec<u8>,
    sections: HashMap<u16, Vec<u8>>,
    pes: HashMap<u16, PesAcc>,
    last_cc: HashMap<u16, u8>,

    v_pending: Vec<u8>,
    v_pending_pts: u64,
    v_frame_dur: u64,

    a_buf: Vec<u8>,
    a_next_pts: f64,
    a_have_pts: bool,

    pub bytes_in: u64,
    pub packets: u64,
    pub discontinuities: u64,
}

impl TsDemuxer {
    pub fn new() -> Self {
        Self {
            target_program: None,
            pmt_pid: None,
            program_number: 0,
            video_pid: None,
            audio_pid: None,
            video_info: None,
            pat_pmts: Vec::new(),
            pmt_streams: HashMap::new(),
            rem: Vec::new(),
            sections: HashMap::new(),
            pes: HashMap::new(),
            last_cc: HashMap::new(),
            v_pending: Vec::new(),
            v_pending_pts: 0,
            v_frame_dur: 3600,
            a_buf: Vec::new(),
            a_next_pts: 0.0,
            a_have_pts: false,
            bytes_in: 0,
            packets: 0,
            discontinuities: 0,
        }
    }

    pub fn set_target_program(&mut self, program: Option<u16>) {
        self.target_program = program;
        self.pmt_pid = None;
        self.program_number = 0;
        self.video_pid = None;
        self.audio_pid = None;
        self.video_info = None;
        self.pat_pmts.clear();
        self.pmt_streams.clear();
        self.sections.clear();
        self.pes.clear();
        self.v_pending.clear();
        self.v_pending_pts = 0;
        self.a_buf.clear();
        self.a_have_pts = false;
    }

    pub fn push(&mut self, chunk: &[u8], out: &mut Vec<DemuxEvent>) {
        if chunk.is_empty() {
            return;
        }
        self.bytes_in += chunk.len() as u64;
        self.rem.extend_from_slice(chunk);

        let mut off = 0;
        let len = self.rem.len();
        while off + 188 <= len {
            if self.rem[off] != 0x47 {
                let mut found = None;
                for k in (off + 1)..=(len - 188) {
                    if self.rem[k] == 0x47 && (k + 376 >= len || self.rem[k + 188] == 0x47) {
                        found = Some(k);
                        break;
                    }
                }
                match found {
                    Some(k) => {
                        off = k;
                        continue;
                    }
                    None => {
                        off = len;
                        break;
                    }
                }
            }
            let pkt: [u8; 188] = self.rem[off..off + 188].try_into().unwrap();
            self.packet(&pkt, out);
            off += 188;
        }
        if off > 0 {
            self.rem.drain(..off);
        }
    }

    pub fn flush(&mut self, out: &mut Vec<DemuxEvent>) {
        let pids: Vec<u16> = self.pes.keys().copied().collect();
        for pid in pids {
            self.flush_pes(pid, out);
        }
        if !self.v_pending.is_empty() {
            let data = std::mem::take(&mut self.v_pending);
            let pts = self.v_pending_pts;
            Self::emit_video(data, pts, pts, out);
        }
    }

    pub fn reset_for_resync(&mut self) {
        self.pes.clear();
        self.v_pending.clear();
        self.a_buf.clear();
        self.a_have_pts = false;
    }

    fn packet(&mut self, b: &[u8; 188], out: &mut Vec<DemuxEvent>) {
        self.packets += 1;
        let pusi = (b[1] & 0x40) != 0;
        let pid = (((b[1] & 0x1f) as u16) << 8) | (b[2] as u16);
        let afc = (b[3] >> 4) & 3;
        let cc = b[3] & 0x0f;

        if let Some(&prev) = self.last_cc.get(&pid) {
            if ((prev + 1) & 0x0f) != cc && (afc & 1) != 0 {
                self.discontinuities += 1;
            }
        }
        self.last_cc.insert(pid, cc);

        let mut p = 4usize;
        let mut disc = false;
        if (afc & 2) != 0 {
            if p >= 188 {
                return;
            }
            let afl = b[p] as usize;
            if p + 1 < 188 && afl > 0 {
                disc = (b[p + 1] & 0x80) != 0;
            }
            p += 1 + afl;
        }
        if (afc & 1) == 0 || p >= 188 || pid == 0x1fff {
            return;
        }
        let payload = &b[p..188];

        if pid == 0
            || Some(pid) == self.pmt_pid
            || (self.pmt_pid.is_none() && self.pat_pmts.iter().any(|&(_, pp)| pp == pid))
        {
            self.section(pid, payload, pusi, out);
            return;
        }
        if Some(pid) == self.video_pid {
            self.pes_packet(pid, payload, pusi, true, disc, out);
        } else if Some(pid) == self.audio_pid {
            self.pes_packet(pid, payload, pusi, false, disc, out);
        }
    }

    fn section(&mut self, pid: u16, payload: &[u8], pusi: bool, out: &mut Vec<DemuxEvent>) {
        let mut buf = self.sections.remove(&pid).unwrap_or_default();
        if pusi {
            if payload.is_empty() {
                self.sections.insert(pid, buf);
                return;
            }
            let ptr = payload[0] as usize;
            if 1 + ptr <= payload.len() {
                buf = payload[1 + ptr..].to_vec();
            } else {
                buf.clear();
            }
        } else {
            buf.extend_from_slice(payload);
        }

        while buf.len() >= 3 {
            let len = (((buf[1] & 0x0f) as usize) << 8) | (buf[2] as usize);
            let total = 3 + len;
            if buf.len() < total {
                break;
            }
            let sec = buf[..total].to_vec();
            buf.drain(..total);
            self.section_complete(&sec, out);
        }
        self.sections.insert(pid, buf);
    }

    fn target_absent_from_pat(&self) -> bool {
        match self.target_program {
            None => true,
            Some(tp) => !self.pat_pmts.is_empty() && !self.pat_pmts.iter().any(|&(p, _)| p == tp),
        }
    }

    fn section_complete(&mut self, s: &[u8], out: &mut Vec<DemuxEvent>) {
        if s.len() < 12 {
            return;
        }
        let tid = s[0];
        if tid == 0 {
            self.pat_pmts.clear();
            let mut i = 8;
            while i + 4 <= s.len() - 4 {
                let prog = ((s[i] as u16) << 8) | (s[i + 1] as u16);
                let ppid = (((s[i + 2] & 0x1f) as u16) << 8) | (s[i + 3] as u16);
                if prog != 0 {
                    self.pat_pmts.push((prog, ppid));
                    if self.target_program == Some(prog) && self.pmt_pid != Some(ppid) {
                        self.pmt_pid = Some(ppid);
                        self.program_number = prog;
                        self.video_pid = None;
                        self.audio_pid = None;
                    }
                }
                i += 4;
            }
            if self.pmt_pid.is_none() && self.target_absent_from_pat() {
                // Target not in PAT: resolve via deterministic first MPEG-2 video PMT.
                for &(prog, ppid) in &self.pat_pmts {
                    if let Some(&(_, v, a, pcr)) = self.pmt_streams.get(&ppid) {
                        if v.is_some() {
                            self.pmt_pid = Some(ppid);
                            self.program_number = prog;
                            self.video_pid = v;
                            self.audio_pid = a;
                            out.push(DemuxEvent::Streams(StreamIds {
                                program_number: prog,
                                pmt_pid: ppid,
                                video_pid: v.unwrap_or(0),
                                audio_pid: a.unwrap_or(0),
                                pcr_pid: pcr,
                            }));
                            break;
                        }
                    }
                }
            }
        } else if tid == 2 {
            let sec_prog = ((s[3] as u16) << 8) | (s[4] as u16);
            if self.pmt_pid.is_some() && sec_prog != self.program_number {
                return;
            }
            let pcr = (((s[8] & 0x1f) as u16) << 8) | (s[9] as u16);
            let pil = (((s[10] & 0x0f) as usize) << 8) | (s[11] as usize);
            let mut k = 12 + pil;
            let mut v = None;
            let mut a = None;
            while k + 5 <= s.len() - 4 {
                let st = s[k];
                let ep = (((s[k + 1] & 0x1f) as u16) << 8) | (s[k + 2] as u16);
                let el = (((s[k + 3] & 0x0f) as usize) << 8) | (s[k + 4] as usize);
                k += 5;
                if st == 0x02 {
                    if v.is_none() {
                        v = Some(ep);
                    }
                } else if matches!(st, 0x0f | 0x11 | 0x03 | 0x04) && a.is_none() {
                    a = Some(ep);
                }
                k += el;
            }
            if let Some((_, ppid)) = self.pat_pmts.iter().find(|&&(p, _)| p == sec_prog).copied() {
                self.pmt_streams.insert(ppid, (sec_prog, v, a, pcr));
            }
            if self.pmt_pid.is_none() && self.target_absent_from_pat() {
                // Target is None or absent from PAT: pick first PAT entry with MPEG-2 video (0x02).
                for &(prog, ppid) in &self.pat_pmts {
                    if let Some(&(_, mv, ma, mpcr)) = self.pmt_streams.get(&ppid) {
                        if mv.is_some() {
                            self.pmt_pid = Some(ppid);
                            self.program_number = prog;
                            self.video_pid = mv;
                            self.audio_pid = ma;
                            out.push(DemuxEvent::Streams(StreamIds {
                                program_number: prog,
                                pmt_pid: ppid,
                                video_pid: mv.unwrap_or(0),
                                audio_pid: ma.unwrap_or(0),
                                pcr_pid: mpcr,
                            }));
                            break;
                        }
                    }
                }
            } else if (v.is_some() || a.is_some()) && (v != self.video_pid || a != self.audio_pid) {
                self.video_pid = v;
                self.audio_pid = a;
                out.push(DemuxEvent::Streams(StreamIds {
                    program_number: self.program_number,
                    pmt_pid: self.pmt_pid.unwrap_or(0),
                    video_pid: v.unwrap_or(0),
                    audio_pid: a.unwrap_or(0),
                    pcr_pid: pcr,
                }));
            }
        }
    }

    fn pes_packet(
        &mut self,
        pid: u16,
        payload: &[u8],
        pusi: bool,
        is_video: bool,
        disc: bool,
        out: &mut Vec<DemuxEvent>,
    ) {
        if pusi {
            self.flush_pes(pid, out);
            if disc && !is_video {
                self.a_buf.clear();
                self.a_have_pts = false;
            }
            let mut acc = PesAcc {
                buf: Vec::with_capacity(8192),
                pts: 0,
                dts: 0,
                is_video,
            };
            if payload.len() >= 9 && payload[0] == 0 && payload[1] == 0 && payload[2] == 1 {
                let flags = payload[7];
                let hl = payload[8] as usize;
                let data_start = 9 + hl;
                if (flags & 0x80) != 0 && payload.len() >= 14 {
                    acc.pts = read_pts(&payload[9..14]);
                }
                if (flags & 0x40) != 0 && payload.len() >= 19 {
                    acc.dts = read_pts(&payload[14..19]);
                } else {
                    acc.dts = acc.pts;
                }
                if data_start < payload.len() {
                    acc.buf.extend_from_slice(&payload[data_start..]);
                }
            } else {
                acc.buf.extend_from_slice(payload);
            }
            self.pes.insert(pid, acc);
        } else if let Some(cur) = self.pes.get_mut(&pid) {
            cur.buf.extend_from_slice(payload);
        }
    }

    fn flush_pes(&mut self, pid: u16, out: &mut Vec<DemuxEvent>) {
        let Some(acc) = self.pes.remove(&pid) else {
            return;
        };
        if acc.buf.is_empty() {
            return;
        }
        if acc.is_video {
            self.video_pes(&acc.buf, acc.pts, acc.dts, out);
        } else {
            self.audio_pes(&acc.buf, acc.pts, out);
        }
    }

    fn video_pes(&mut self, es: &[u8], pts: u64, dts: u64, out: &mut Vec<DemuxEvent>) {
        if self.video_info.is_none() {
            if let Some(info) = parse_seq_header(es) {
                if info.fps > 0.0 {
                    self.v_frame_dur = (90000.0 / info.fps).round() as u64;
                }
                self.video_info = Some(info.clone());
                out.push(DemuxEvent::VideoInfo(info));
            }
        }

        let first_pic = find_start_code(es, 0x00, 0);
        if !self.v_pending.is_empty() {
            if let Some(fp) = first_pic {
                let mut split = fp;
                if let Some(seq) = find_start_code(es, 0xb3, 0) {
                    if seq < split {
                        split = seq;
                    }
                }
                if let Some(gop) = find_start_code(es, 0xb8, 0) {
                    if gop < split {
                        split = gop;
                    }
                }
                let mut au = std::mem::take(&mut self.v_pending);
                au.extend_from_slice(&es[..split]);
                Self::emit_video(au, self.v_pending_pts, dts, out);
                self.v_pending = es[split..].to_vec();
                self.v_pending_pts = pts;
            } else {
                self.v_pending.extend_from_slice(es);
            }
        } else {
            self.v_pending = es.to_vec();
            self.v_pending_pts = pts;
        }

        loop {
            let Some(p1) = find_start_code(&self.v_pending, 0x00, 0) else {
                break;
            };
            let Some(p2) = find_start_code(&self.v_pending, 0x00, p1 + 4) else {
                break;
            };
            let mut split = p2;
            if let Some(seq) = find_start_code(&self.v_pending, 0xb3, p1 + 4) {
                if seq < split {
                    split = seq;
                }
            }
            if let Some(gop) = find_start_code(&self.v_pending, 0xb8, p1 + 4) {
                if gop < split {
                    split = gop;
                }
            }
            let au = self.v_pending[..split].to_vec();
            self.v_pending.drain(..split);
            let p = self.v_pending_pts;
            Self::emit_video(au, p, p, out);
            self.v_pending_pts = p.wrapping_add(self.v_frame_dur);
        }
    }

    fn emit_video(data: Vec<u8>, pts: u64, dts: u64, out: &mut Vec<DemuxEvent>) {
        let is_keyframe = has_keyframe(&data);
        out.push(DemuxEvent::VideoAu(VideoAu {
            data,
            pts,
            dts,
            is_keyframe,
        }));
    }

    fn audio_pes(&mut self, es: &[u8], pts: u64, out: &mut Vec<DemuxEvent>) {
        if !self.a_have_pts {
            self.a_next_pts = pts as f64;
            self.a_have_pts = true;
        }
        self.a_buf.extend_from_slice(es);
        let mut off = 0usize;
        while off + 7 <= self.a_buf.len() {
            let Some(h) = parse_adts_header(&self.a_buf, off) else {
                off += 1;
                continue;
            };
            if off + h.frame_len > self.a_buf.len() {
                break;
            }
            let next = off + h.frame_len;
            if next + 7 <= self.a_buf.len() && parse_adts_header(&self.a_buf, next).is_none() {
                off += 1;
                continue;
            }
            let raw = self.a_buf[off + h.hlen..next].to_vec();
            out.push(DemuxEvent::AudioFrame(AudioFrame {
                data: raw,
                pts: self.a_next_pts.round() as u64,
                rate: h.rate,
                channels: h.channels,
                profile: h.profile,
                sfi: h.sfi,
            }));
            self.a_next_pts += 1024.0 * 90000.0 / (h.rate as f64);
            off = next;
        }
        if off > 0 {
            self.a_buf.drain(..off);
        }
    }
}

fn read_pts(b: &[u8]) -> u64 {
    (((b[0] as u64 >> 1) & 7) << 30)
        | ((b[1] as u64) << 22)
        | (((b[2] as u64 >> 1) & 0x7f) << 15)
        | ((b[3] as u64) << 7)
        | ((b[4] as u64) >> 1)
}

pub fn find_start_code(buf: &[u8], code: u8, from: usize) -> Option<usize> {
    if buf.len() < from + 4 {
        return None;
    }
    let mut i = from;
    while i + 3 < buf.len() {
        if buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1 && buf[i + 3] == code {
            return Some(i);
        }
        i += 1;
    }
    None
}

fn has_keyframe(au: &[u8]) -> bool {
    if find_start_code(au, 0xb3, 0).is_some() || find_start_code(au, 0xb8, 0).is_some() {
        return true;
    }
    if let Some(p) = find_start_code(au, 0x00, 0) {
        if p + 5 < au.len() {
            let pic_type = (au[p + 5] >> 3) & 7;
            return pic_type == 1;
        }
    }
    false
}

fn parse_seq_header(es: &[u8]) -> Option<VideoInfo> {
    let i = find_start_code(es, 0xb3, 0)?;
    if i + 8 > es.len() {
        return None;
    }
    let o = i + 4;
    let w = ((es[o] as u32) << 4) | ((es[o + 1] as u32) >> 4);
    let h = (((es[o + 1] & 0x0f) as u32) << 8) | (es[o + 2] as u32);
    let frc = es[o + 3] & 0x0f;
    let fps = match frc {
        1 => 24000.0 / 1001.0,
        2 => 24.0,
        3 => 25.0,
        4 => 30000.0 / 1001.0,
        5 => 30.0,
        6 => 50.0,
        7 => 60000.0 / 1001.0,
        8 => 60.0,
        _ => 25.0,
    };
    Some(VideoInfo {
        width: w,
        height: h,
        frame_rate_code: frc,
        fps,
    })
}

struct AdtsHeader {
    hlen: usize,
    frame_len: usize,
    profile: u8,
    channels: u8,
    rate: u32,
    sfi: u8,
}

fn parse_adts_header(b: &[u8], off: usize) -> Option<AdtsHeader> {
    if off + 7 > b.len() {
        return None;
    }
    if b[off] != 0xff || (b[off + 1] & 0xf6) != 0xf0 {
        return None;
    }
    let sfi = ((b[off + 2] >> 2) & 0x0f) as usize;
    if sfi > 12 {
        return None;
    }
    let ch = ((b[off + 2] & 1) << 2) | (b[off + 3] >> 6);
    if ch < 1 || ch > 7 {
        return None;
    }
    let prot_absent = b[off + 1] & 1;
    let hlen = if prot_absent != 0 { 7 } else { 9 };
    let frame_len = (((b[off + 3] & 3) as usize) << 11)
        | ((b[off + 4] as usize) << 3)
        | ((b[off + 5] as usize) >> 5);
    if frame_len < hlen || frame_len > 8191 {
        return None;
    }
    Some(AdtsHeader {
        hlen,
        frame_len,
        profile: (b[off + 2] >> 6) & 3,
        channels: ch,
        rate: ADTS_RATES[sfi],
        sfi: sfi as u8,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ts_section_packet(pid: u16, cc: u8, sec: &[u8]) -> [u8; 188] {
        let mut pkt = [0xffu8; 188];
        pkt[0] = 0x47;
        pkt[1] = 0x40 | ((pid >> 8) as u8 & 0x1f);
        pkt[2] = pid as u8;
        pkt[3] = 0x10 | (cc & 0x0f);
        pkt[4] = 0x00; // pointer_field
        let n = sec.len().min(183);
        pkt[5..5 + n].copy_from_slice(&sec[..n]);
        pkt
    }

    fn build_pat(progs: &[(u16, u16)]) -> Vec<u8> {
        let mut sec = vec![0x00u8, 0xb0, 0x00, 0x00, 0x01, 0xc1, 0x00, 0x00];
        for &(prog, pid) in progs {
            sec.push((prog >> 8) as u8);
            sec.push(prog as u8);
            sec.push(0xe0 | ((pid >> 8) as u8 & 0x1f));
            sec.push(pid as u8);
        }
        sec.extend_from_slice(&[0, 0, 0, 0]);
        let slen = sec.len() - 3;
        sec[1] = 0xb0 | ((slen >> 8) as u8 & 0x0f);
        sec[2] = slen as u8;
        sec
    }

    fn build_pmt(prog: u16, pcr_pid: u16, streams: &[(u8, u16)]) -> Vec<u8> {
        let mut sec = vec![
            0x02u8,
            0xb0,
            0x00,
            (prog >> 8) as u8,
            prog as u8,
            0xc1,
            0x00,
            0x00,
            0xe0 | ((pcr_pid >> 8) as u8 & 0x1f),
            pcr_pid as u8,
            0xf0,
            0x00,
        ];
        for &(st, ep) in streams {
            sec.push(st);
            sec.push(0xe0 | ((ep >> 8) as u8 & 0x1f));
            sec.push(ep as u8);
            sec.push(0xf0);
            sec.push(0x00);
        }
        sec.extend_from_slice(&[0, 0, 0, 0]);
        let slen = sec.len() - 3;
        sec[1] = 0xb0 | ((slen >> 8) as u8 & 0x0f);
        sec[2] = slen as u8;
        sec
    }

    #[test]
    fn selects_target_program_and_ignores_stray_pmt() {
        let mut d = TsDemuxer::new();
        d.set_target_program(Some(23610));
        let mut out = Vec::new();
        let pat = build_pat(&[(23608, 0x0101), (23610, 0x0103)]);
        let pmt1 = build_pmt(23608, 0x0111, &[(0x02, 0x0111), (0x0f, 0x0112)]);
        let pmt2 = build_pmt(23610, 0x0131, &[(0x02, 0x0131), (0x0f, 0x0132)]);

        d.push(&ts_section_packet(0, 0, &pat), &mut out);
        // Stray PMT for 23608 must be ignored.
        d.push(&ts_section_packet(0x0101, 0, &pmt1), &mut out);
        assert_eq!(d.video_pid, None);

        // Target PMT for 23610 locks onto 0x0131 / 0x0132.
        d.push(&ts_section_packet(0x0103, 0, &pmt2), &mut out);
        assert_eq!(d.program_number, 23610);
        assert_eq!(d.video_pid, Some(0x0131));
        assert_eq!(d.audio_pid, Some(0x0132));

        // Stray PMT arriving on the locked PMT PID with wrong program_number is ignored.
        d.push(&ts_section_packet(0x0103, 1, &pmt1), &mut out);
        assert_eq!(d.video_pid, Some(0x0131));
        assert_eq!(d.audio_pid, Some(0x0132));
    }

    #[test]
    fn switches_program_cleanly_via_set_target_program() {
        let mut d = TsDemuxer::new();
        let mut out = Vec::new();
        let pat = build_pat(&[(23608, 0x0101), (23610, 0x0103)]);
        let pmt1 = build_pmt(23608, 0x0111, &[(0x02, 0x0111), (0x0f, 0x0112)]);
        let pmt2 = build_pmt(23610, 0x0131, &[(0x02, 0x0131), (0x0f, 0x0132)]);

        d.set_target_program(Some(23608));
        d.push(&ts_section_packet(0, 0, &pat), &mut out);
        d.push(&ts_section_packet(0x0101, 0, &pmt1), &mut out);
        assert_eq!(d.video_pid, Some(0x0111));

        d.set_target_program(Some(23610));
        assert_eq!(d.video_pid, None);
        d.push(&ts_section_packet(0, 1, &pat), &mut out);
        d.push(&ts_section_packet(0x0103, 1, &pmt2), &mut out);
        assert_eq!(d.program_number, 23610);
        assert_eq!(d.video_pid, Some(0x0131));
        assert_eq!(d.audio_pid, Some(0x0132));
    }

    #[test]
    fn falls_back_to_first_mpeg2_video_program_skipping_data_and_1seg() {
        let mut d = TsDemuxer::new();
        let mut out = Vec::new();
        // Program 23864 is data-only, 23992 is 1-seg (0x1b), 23608 is MPEG-2 (0x02).
        let pat = build_pat(&[(23864, 0x1101), (23992, 0x1fc8), (23608, 0x0101)]);
        let pmt_data = build_pmt(23864, 0x1fff, &[(0x0d, 0x1140)]);
        let pmt_1seg = build_pmt(23992, 0x0281, &[(0x1b, 0x0281), (0x0f, 0x0283)]);
        let pmt_tv = build_pmt(23608, 0x0111, &[(0x02, 0x0111), (0x0f, 0x0112)]);

        d.push(&ts_section_packet(0, 0, &pat), &mut out);
        d.push(&ts_section_packet(0x1101, 0, &pmt_data), &mut out);
        assert_eq!(d.video_pid, None);
        d.push(&ts_section_packet(0x1fc8, 0, &pmt_1seg), &mut out);
        assert_eq!(d.video_pid, None);
        d.push(&ts_section_packet(0x0101, 0, &pmt_tv), &mut out);
        assert_eq!(d.program_number, 23608);
        assert_eq!(d.video_pid, Some(0x0111));
        assert_eq!(d.audio_pid, Some(0x0112));
    }

    #[test]
    fn strict_target_program_never_falls_back_across_resyncs() {
        let mut d = TsDemuxer::new();
        d.set_target_program(Some(23608));
        let mut out = Vec::new();
        let pat = build_pat(&[(23610, 0x0130), (23608, 0x0101)]);
        let pmt_mx2 = build_pmt(23610, 0x0131, &[(0x02, 0x0131), (0x0f, 0x0132)]);
        let pmt_mx1 = build_pmt(23608, 0x0111, &[(0x02, 0x0111), (0x0f, 0x0112)]);

        // MX2 PMT arrives before PAT and before MX1 PMT: must NOT lock onto 23610.
        d.push(&ts_section_packet(0x0130, 0, &pmt_mx2), &mut out);
        assert_eq!(d.program_number, 0);
        assert_eq!(d.video_pid, None);

        // PAT arrives: 23608 is present, so 23610 must still NOT be selected even if its PMT arrives again.
        d.push(&ts_section_packet(0, 0, &pat), &mut out);
        d.push(&ts_section_packet(0x0130, 1, &pmt_mx2), &mut out);
        assert_eq!(d.program_number, 23608);
        assert_eq!(d.video_pid, None);

        // MX1 PMT arrives: locks onto 23608 / 0x0111.
        d.push(&ts_section_packet(0x0101, 0, &pmt_mx1), &mut out);
        assert_eq!(d.program_number, 23608);
        assert_eq!(d.video_pid, Some(0x0111));
        assert_eq!(d.audio_pid, Some(0x0112));

        // Across repeated resyncs, 23608 remains locked and 23610 PMT is ignored.
        for cc in 1u8..=3 {
            d.reset_for_resync();
            d.push(&ts_section_packet(0x0130, cc + 1, &pmt_mx2), &mut out);
            assert_eq!(d.program_number, 23608);
            assert_eq!(d.video_pid, Some(0x0111));
            assert_eq!(d.audio_pid, Some(0x0112));
        }
    }

    #[test]
    #[ignore]
    fn mx_mux_capture_demuxes_both_services_independently() {
        let bytes = std::fs::read("/workspace/agy-brief/mx-mux.ts").expect("read mx-mux.ts");
        for &(sid, want_vpid, want_apid) in &[(23608u16, 0x0111u16, 0x0112u16), (23610u16, 0x0131u16, 0x0132u16)] {
            let mut d = TsDemuxer::new();
            d.set_target_program(Some(sid));
            let mut out = Vec::new();
            for chunk in bytes.chunks(65536) {
                d.push(chunk, &mut out);
            }
            d.flush(&mut out);
            let mut stream_events = 0usize;
            let mut v_aus = 0usize;
            let mut keyframes = 0usize;
            let mut a_frames = 0usize;
            let mut mono_pts = true;
            let mut prev_kf_pts = 0u64;
            for ev in &out {
                match ev {
                    DemuxEvent::Streams(s) => {
                        stream_events += 1;
                        assert_eq!(s.program_number, sid);
                        assert_eq!(s.video_pid, want_vpid);
                        assert_eq!(s.audio_pid, want_apid);
                    }
                    DemuxEvent::VideoAu(au) => {
                        v_aus += 1;
                        if au.is_keyframe {
                            keyframes += 1;
                            if au.pts < prev_kf_pts {
                                mono_pts = false;
                            }
                            prev_kf_pts = au.pts;
                        }
                    }
                    DemuxEvent::AudioFrame(_) => a_frames += 1,
                    _ => {}
                }
            }
            println!(
                "MX sid={sid}: streams={stream_events} v_aus={v_aus} keyframes={keyframes} a_frames={a_frames} mono_kf_pts={mono_pts}"
            );
            assert_eq!(stream_events, 1, "zero PMT flaps for sid {sid}");
            assert!(v_aus >= 165, "expected >=165 video AUs for sid {sid}, got {v_aus}");
            assert!(mono_pts);
        }
    }

    #[test]
    fn shared_video_pid_locks_strict_target_1024_even_when_1025_pmt_arrives_first() {
        // NHK-shaped mux: PAT lists 1025 (NHK総合2) and 1024 (NHK総合1) sharing
        // video PID 0x0100, with 1025's PMT arriving before 1024's PMT.
        let mut d = TsDemuxer::new();
        d.set_target_program(Some(1024));
        let mut out = Vec::new();
        let pat = build_pat(&[(1025, 0x0200), (1024, 0x0201)]);
        let pmt_1025 = build_pmt(1025, 0x0100, &[(0x02, 0x0100), (0x0f, 0x0111)]);
        let pmt_1024 = build_pmt(1024, 0x0100, &[(0x02, 0x0100), (0x0f, 0x0110)]);
        d.push(&ts_section_packet(0, 0, &pat), &mut out);
        assert!(out.is_empty());

        // Sibling 1025 PMT arrives first with shared MPEG-2 video PID 0x0100.
        d.push(&ts_section_packet(0x0200, 0, &pmt_1025), &mut out);
        assert!(
            out.is_empty(),
            "must NOT lock sibling 1025 when target 1024 is in PAT"
        );

        // Target 1024 PMT arrives next.
        d.push(&ts_section_packet(0x0201, 0, &pmt_1024), &mut out);
        assert_eq!(out.len(), 1);
        match &out[0] {
            DemuxEvent::Streams(s) => {
                assert_eq!(s.program_number, 1024);
                assert_eq!(s.video_pid, 0x0100);
                assert_eq!(s.audio_pid, 0x0110);
            }
            _ => panic!("expected Streams(1024)"),
        }
    }
}
