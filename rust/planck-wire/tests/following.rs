//! The consumers' rules as cases, in a file that the C++ codec reads as
//! well: `tests/fixtures/wire/following_cases.txt` at the top of the
//! repository, checked there by `tests/unit/following_test.cpp`.
//!
//! A case is what a consumer follows, the venue that speaks, and the
//! verdict with what the consumer follows afterwards. Both codecs must
//! agree with every line, so a consumer written in either language
//! refuses the same venues.

use std::path::PathBuf;

use planck_wire::{Following, VenueId, Verdict};

struct Case {
    line: usize,
    before: Following,
    seen: VenueId,
    seen_epoch: u64,
    verdict: String,
    after: Following,
}

fn cases_path() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../tests/fixtures/wire/following_cases.txt")
}

fn numbers(part: &str, line: usize) -> Vec<u64> {
    part.split_whitespace()
        .map(|word| {
            word.parse()
                .unwrap_or_else(|error| panic!("line {line}: {word}: {error}"))
        })
        .collect()
}

fn following(fields: &[u64], allow_unmanaged: bool) -> Following {
    Following {
        started: fields[0] != 0,
        venue: VenueId {
            history_high: fields[1],
            history_low: fields[2],
            generation: fields[3],
        },
        epoch: fields[4],
        allow_unmanaged,
    }
}

fn read_cases() -> Vec<Case> {
    let path = cases_path();
    let text = std::fs::read_to_string(&path)
        .unwrap_or_else(|error| panic!("{}: {error}", path.display()));
    let mut cases = Vec::new();
    for (index, text) in text.lines().enumerate() {
        let line = index + 1;
        if text.is_empty() || text.starts_with('#') {
            continue;
        }
        let parts: Vec<&str> = text.split('|').collect();
        assert_eq!(parts.len(), 3, "line {line} is not a case: {text}");
        let before = numbers(parts[0], line);
        let seen = numbers(parts[1], line);
        let (verdict, after) = parts[2]
            .trim()
            .split_once(' ')
            .unwrap_or_else(|| panic!("line {line} has no verdict: {text}"));
        let after = numbers(after, line);
        assert_eq!(
            (before.len(), seen.len(), after.len()),
            (6, 4, 5),
            "line {line} is not a case: {text}"
        );
        let allow_unmanaged = before[5] != 0;
        cases.push(Case {
            line,
            before: following(&before, allow_unmanaged),
            seen: VenueId {
                history_high: seen[0],
                history_low: seen[1],
                generation: seen[2],
            },
            seen_epoch: seen[3],
            verdict: verdict.to_owned(),
            after: following(&after, allow_unmanaged),
        });
    }
    cases
}

#[test]
fn agrees_with_every_case_in_the_shared_file() {
    let cases = read_cases();
    assert!(cases.len() >= 30, "the file is missing or cut short");
    let mut seen = [0usize; Verdict::ALL.len()];
    for case in &cases {
        let line = case.line;
        let verdict = case.before.judge(&case.seen, case.seen_epoch);
        assert_eq!(verdict.name(), case.verdict, "line {line}");
        seen[verdict as usize] += 1;

        let mut follows = case.before;
        assert_eq!(
            follows.take(&case.seen, case.seen_epoch),
            verdict,
            "line {line}"
        );
        assert_eq!(
            follows, case.after,
            "line {line}: what is followed afterwards"
        );
        if !verdict.accepted() {
            assert_eq!(
                follows, case.before,
                "line {line}: a refusal changed something"
            );
        }
    }
    for verdict in Verdict::ALL {
        assert!(seen[verdict as usize] > 0, "no case for {}", verdict.name());
    }
}
