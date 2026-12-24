use std::fs;
use std::path::PathBuf;
use std::process::{Command, Output};
use std::sync::atomic::{AtomicU64, Ordering};

struct Runs {
    root: PathBuf,
    baseline: PathBuf,
    candidate: PathBuf,
}

impl Runs {
    fn new() -> Self {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let root = loop {
            let path = std::env::temp_dir().join(format!(
                "ezy-gc-run-diff-{}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            ));
            match fs::create_dir(&path) {
                Ok(()) => break path,
                Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(error) => panic!("{error}"),
            }
        };
        let baseline = root.join("base run");
        let candidate = root.join("candidate run");
        fs::create_dir(&baseline).unwrap();
        fs::create_dir(&candidate).unwrap();
        Self {
            root,
            baseline,
            candidate,
        }
    }

    fn logs(&self, baseline: &str, candidate: &str) {
        fs::write(self.baseline.join("run.log"), baseline).unwrap();
        fs::write(self.candidate.join("run.log"), candidate).unwrap();
    }

    fn matching_bmp(&self, name: &str) {
        fs::write(self.baseline.join(name), b"BMimage").unwrap();
        fs::write(self.candidate.join(name), b"BMimage").unwrap();
    }

    fn compare(&self, expected_code: i32, args: &[&str]) -> String {
        let Output {
            status,
            stdout,
            stderr,
        } = Command::new(env!("CARGO_BIN_EXE_ezy_gc_run_diff"))
            .arg(&self.baseline)
            .arg(&self.candidate)
            .args(["--stem", "race"])
            .args(args)
            .output()
            .unwrap();
        let stdout = String::from_utf8(stdout).unwrap();
        let stderr = String::from_utf8(stderr).unwrap();
        assert_eq!(status.code(), Some(expected_code), "{stdout}\n{stderr}");
        if expected_code == 2 { stderr } else { stdout }
    }
}

impl Drop for Runs {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.root);
    }
}

fn row(field: u32, instructions: u64) -> String {
    format!(
        "field {field}: instructions {instructions} | interrupts VI={field} PE_TOKEN=0 \
         PE_FINISH=0 CP=0 DI=0 SI=0 EXI=0 AI=0 DSP=0 MI=0 GPU_ERR=0 RSW=0 DEBUG=0 HSP=0 \
         | DI reads 0 | FIFO bytes 0 | GX nop=0 cp=0 xf=0 indx=0 dl=0 inval=0 bp=0 prim=0 \
         | primitives 0 vertices 0 | DSP mails 0\n"
    )
}

fn rows(fields: &[u32]) -> String {
    fields
        .iter()
        .map(|&field| row(field, u64::from(field)))
        .collect()
}

#[test]
fn matches_crlf_and_lf() {
    let runs = Runs::new();
    let log = rows(&[60, 120]);
    let candidate = format!(
        "\u{feff}{}\r\nXFB 4x4 saved to race_120.bmp\r\n",
        log.replace('\n', "\r\n")
    );
    runs.logs(&log, &candidate);
    runs.matching_bmp("race_60.bmp");
    runs.matching_bmp("race_120.bmp");
    let output = runs.compare(0, &[]);
    assert!(
        output.contains("2 counter rows, 2 periodic BMPs, 0 final BMPs"),
        "{output}"
    );
}

#[test]
fn reports_earliest_field_numerically() {
    let runs = Runs::new();
    runs.logs(&rows(&[60, 120, 4800]), &(rows(&[60, 120]) + &row(4800, 3)));
    runs.matching_bmp("race_60.bmp");
    runs.matching_bmp("race_120.bmp");
    fs::write(runs.candidate.join("race_120.bmp"), b"BMother").unwrap();
    let output = runs.compare(1, &[]);
    assert!(
        output.contains("field 120") && output.contains("periodic BMP"),
        "{output}"
    );
    assert!(!output.contains("4800"), "{output}");

    fs::write(runs.candidate.join("race_60.bmp"), b"BMother").unwrap();
    let output = runs.compare(1, &[]);
    assert!(output.contains("field 60"), "{output}");
}

#[test]
fn reports_changed_and_missing_at_same_field() {
    let runs = Runs::new();
    runs.logs(&row(60, 60), &row(60, 61));
    fs::write(runs.baseline.join("race_60.bmp"), b"BMimage").unwrap();
    let output = runs.compare(1, &[]);
    assert!(
        output.contains("field 60") && output.contains("counter row"),
        "{output}"
    );
    assert!(
        output.contains("baseline: field 60: instructions 60"),
        "{output}"
    );
    assert!(
        output.contains("candidate: field 60: instructions 61"),
        "{output}"
    );
    assert!(
        output.contains("periodic BMP missing in candidate"),
        "{output}"
    );

    runs.logs(&rows(&[60, 120]), &rows(&[120]));
    let output = runs.compare(1, &[]);
    assert!(
        output.contains("counter row missing in candidate"),
        "{output}"
    );
}

#[test]
fn checks_final_bmp_independently() {
    let runs = Runs::new();
    runs.logs(&rows(&[120]), &rows(&[120]));
    runs.matching_bmp("race_120.bmp");
    runs.matching_bmp("race.bmp");
    fs::write(runs.candidate.join("race.bmp"), b"BMother").unwrap();
    let output = runs.compare(1, &[]);
    assert!(
        output.contains("field 120") && output.contains("final BMP differs"),
        "{output}"
    );
    fs::remove_file(runs.candidate.join("race.bmp")).unwrap();
    let output = runs.compare(1, &[]);
    assert!(
        output.contains("field 120") && output.contains("final BMP missing in candidate"),
        "{output}"
    );
}

#[test]
fn uses_numbered_bmps_to_locate_the_final_field() {
    let runs = Runs::new();
    runs.logs(&rows(&[60, 120]), &rows(&[60]));
    runs.matching_bmp("race_120.bmp");
    runs.matching_bmp("race.bmp");
    let output = runs.compare(1, &[]);
    assert!(output.contains("field 120"), "{output}");
    assert!(
        output.contains("counter row missing in candidate"),
        "{output}"
    );
    assert!(!output.contains("final BMP missing"), "{output}");

    runs.logs(&rows(&[120]), "");
    let output = runs.compare(1, &["--dense", "120", "120"]);
    assert!(output.contains("field 120"), "{output}");
    assert!(
        output.contains("counter row missing in candidate"),
        "{output}"
    );
}

#[test]
fn rejects_invalid_bmp_even_when_its_peer_is_missing() {
    let runs = Runs::new();
    runs.logs(&rows(&[120]), &rows(&[120]));
    fs::write(runs.baseline.join("race_120.bmp"), []).unwrap();
    let output = runs.compare(2, &[]);
    assert!(
        output.contains("race_120.bmp") && output.contains("nonempty BMP"),
        "{output}"
    );
}

#[test]
fn dense_catches_common_gap_and_limits_range() {
    let runs = Runs::new();
    runs.logs(&rows(&[3, 4, 6]), &(row(3, 30) + &rows(&[4, 6])));
    runs.matching_bmp("race_4.bmp");
    runs.matching_bmp("race_6.bmp");
    let dense = ["--dense", "4", "6"];
    let output = runs.compare(1, &dense);
    assert!(output.contains("field 5"), "{output}");
    assert!(
        output.contains("counter row missing in both runs"),
        "{output}"
    );
    assert!(
        output.contains("periodic BMP missing in both runs"),
        "{output}"
    );

    runs.logs(&rows(&[3, 4, 5, 6]), &(row(3, 30) + &rows(&[4, 5, 6])));
    runs.matching_bmp("race_5.bmp");
    let output = runs.compare(0, &dense);
    assert!(
        output.contains("3 counter rows, 3 periodic BMPs"),
        "{output}"
    );
}

#[test]
fn rejects_bad_input() {
    let runs = Runs::new();
    fs::write(runs.baseline.join("run.log"), rows(&[60])).unwrap();
    let output = runs.compare(2, &[]);
    assert!(
        output.contains("candidate run") && output.contains("run.log"),
        "{output}"
    );

    runs.logs(
        &rows(&[60]),
        &(rows(&[60]) + "Stopped after 123 instructions, in field 61: error\n"),
    );
    let output = runs.compare(2, &[]);
    assert!(
        output.contains("candidate run") && output.contains("Stopped after"),
        "{output}"
    );

    runs.logs(&rows(&[60]), &rows(&[60, 60]));
    let output = runs.compare(2, &[]);
    assert!(
        output.contains("candidate run") && output.contains("duplicate counter row"),
        "{output}"
    );

    runs.logs(&rows(&[60]), &rows(&[60]));
    assert!(runs.compare(2, &[]).contains("No BMP captures"));
    assert!(
        runs.compare(2, &["--dense", "6", "4"])
            .contains("invalid dense interval")
    );
}
