use std::path::PathBuf;
use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc, Mutex,
};
use std::thread;
use std::time::{Duration, Instant};

use windows::core::{HSTRING, PROPVARIANT};
use windows::Win32::Media::MediaFoundation::*;
use windows::Win32::System::Com::{CoInitializeEx, CoUninitialize, COINIT_MULTITHREADED};

pub struct VideoFrame {
    pub width: usize,
    pub height: usize,
    pub rgba: Vec<u8>,
    pub seq: u64,
}

pub struct Mp4Player {
    pub latest: Arc<Mutex<Option<VideoFrame>>>,
    stop: Arc<AtomicBool>,
}

impl Mp4Player {
    pub fn start(path: PathBuf) -> Self {
        let latest = Arc::new(Mutex::new(None));
        let stop = Arc::new(AtomicBool::new(false));
        let latest_bg = Arc::clone(&latest);
        let stop_bg = Arc::clone(&stop);

        thread::spawn(move || unsafe {
            let _ = CoInitializeEx(None, COINIT_MULTITHREADED);
            if MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET).is_err() {
                CoUninitialize();
                return;
            }
            let _ = run_mf_loop(&path, &latest_bg, &stop_bg);
            let _ = MFShutdown();
            CoUninitialize();
        });

        Self { latest, stop }
    }

    pub fn stop(&self) {
        self.stop.store(true, Ordering::SeqCst);
    }
}

impl Drop for Mp4Player {
    fn drop(&mut self) {
        self.stop();
    }
}

unsafe fn run_mf_loop(
    path: &PathBuf,
    latest: &Arc<Mutex<Option<VideoFrame>>>,
    stop: &Arc<AtomicBool>,
) -> windows::core::Result<()> {
    let mut attrs: Option<IMFAttributes> = None;
    MFCreateAttributes(&mut attrs, 2)?;
    let attrs = attrs.unwrap();
    let _ = attrs.SetUINT32(&MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, 1);

    let hpath = HSTRING::from(path.as_os_str());
    let reader: IMFSourceReader = MFCreateSourceReaderFromURL(&hpath, &attrs)?;

    // Configure output stream to RGB32 (BGRA)
    let media_type: IMFMediaType = MFCreateMediaType()?;
    media_type.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video)?;
    media_type.SetGUID(&MF_MT_SUBTYPE, &MFVideoFormat_RGB32)?;
    reader.SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM.0 as u32, None, &media_type)?;

    let actual_type = reader.GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM.0 as u32)?;
    let frame_size = actual_type.GetUINT64(&MF_MT_FRAME_SIZE).unwrap_or((1280u64 << 32) | 720u64);
    let src_w = (frame_size >> 32) as usize;
    let src_h = (frame_size & 0xFFFF_FFFF) as usize;
    if src_w == 0 || src_h == 0 {
        return Ok(());
    }

    // Fast path: 1:1 copy for <= 1280px wide videos; downscale only for 1080p/4K
    let dst_w = src_w.min(1280);
    let dst_h = if dst_w == src_w {
        src_h
    } else {
        (dst_w * src_h / src_w).max(1)
    };
    let same_size = dst_w == src_w && dst_h == src_h;

    let mut seq = 0u64;
    let mut wall_origin = Instant::now();
    let mut base_ts: Option<i64> = None;
    let mut rgba_buf = vec![255u8; dst_w * dst_h * 4];

    while !stop.load(Ordering::Relaxed) {
        let mut flags = 0u32;
        let mut ts = 0i64;
        let mut sample: Option<IMFSample> = None;
        let hr = reader.ReadSample(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM.0 as u32,
            0,
            None,
            Some(&mut flags),
            Some(&mut ts),
            Some(&mut sample),
        );
        if hr.is_err() {
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM.0 as u32) != 0 {
            let zero = PROPVARIANT::from(0i64);
            let _ = reader.SetCurrentPosition(&windows::core::GUID::zeroed(), &zero);
            wall_origin = Instant::now();
            base_ts = None;
            continue;
        }
        let Some(smp) = sample else { continue; };

        // Exact 1:1 wall-clock pacing (ts is in 100ns units)
        let origin_ts = *base_ts.get_or_insert(ts);
        let rel_us = ((ts - origin_ts).max(0) / 10) as u64;
        let target_time = wall_origin + Duration::from_micros(rel_us);
        let now = Instant::now();
        if target_time > now {
            let mut rem = target_time - now;
            if rem > Duration::from_millis(500) {
                // Discontinuity guard: re-anchor wall clock
                wall_origin = now;
                base_ts = Some(ts);
            } else {
                while rem > Duration::from_millis(12) && !stop.load(Ordering::Relaxed) {
                    thread::sleep(Duration::from_millis(10));
                    let cur = Instant::now();
                    if cur >= target_time {
                        rem = Duration::ZERO;
                        break;
                    }
                    rem = target_time - cur;
                }
                if !rem.is_zero() && !stop.load(Ordering::Relaxed) {
                    thread::sleep(rem);
                }
            }
        } else if now.duration_since(target_time) > Duration::from_millis(75) {
            // Frame is behind real-time wall clock — drop copy to stay strictly 1:1!
            continue;
        }

        let Ok(buf) = smp.ConvertToContiguousBuffer() else { continue; };
        let mut ptr = std::ptr::null_mut();
        let mut cur_len = 0u32;
        if buf.Lock(&mut ptr, None, Some(&mut cur_len)).is_err() {
            continue;
        }
        let expected = src_w * src_h * 4;
        if !ptr.is_null() && (cur_len as usize) >= expected {
            let src = std::slice::from_raw_parts(ptr, expected);
            if same_size {
                // SIMD-friendly 1:1 BGRA -> RGBA swizzle (< 0.4ms for 720p)
                for (s, d) in src.chunks_exact(4).zip(rgba_buf.chunks_exact_mut(4)) {
                    d[0] = s[2];
                    d[1] = s[1];
                    d[2] = s[0];
                    d[3] = 255;
                }
            } else {
                for y in 0..dst_h {
                    let sy = (y * src_h) / dst_h;
                    let srow = sy * src_w * 4;
                    let drow = y * dst_w * 4;
                    for x in 0..dst_w {
                        let sx = (x * src_w) / dst_w;
                        let si = srow + sx * 4;
                        let di = drow + x * 4;
                        rgba_buf[di] = src[si + 2];
                        rgba_buf[di + 1] = src[si + 1];
                        rgba_buf[di + 2] = src[si];
                        rgba_buf[di + 3] = 255;
                    }
                }
            }
            seq += 1;
            if let Ok(mut guard) = latest.lock() {
                *guard = Some(VideoFrame {
                    width: dst_w,
                    height: dst_h,
                    rgba: rgba_buf.clone(),
                    seq,
                });
            }
        }
        let _ = buf.Unlock();
    }
    Ok(())
}
