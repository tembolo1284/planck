#!/usr/bin/env python3
"""planck: book export test and docs.

Run from the top of the repository:   python3 fix_planckd_tests.py

Changes nothing unless every edit fits. Safe to run twice.
"""
import hashlib
import sys

EDITS = [
    ('tests/e2e/apps_smoke.sh',
     'start_venue venue2.log --durable\n',
     'start_venue venue2.log --durable --book-export "$work/book.csv"\n'),
    ('tests/e2e/apps_smoke.sh',
     'expect venue2.log \'^stopping$\' "the venue did not notice the signal"\n',
     'expect venue2.log \'^stopping$\' "the venue did not notice the signal"\n'
     '# Asked to, it writes what was still resting when it stopped: here nothing,\n'
     '# so the file is its heading and no more.\n'
     'expect venue2.log \'^book export rows=0 file=\' "the venue did not export its books on t'
     'he way out"\n'
     '[ "$(cat "$work/book.csv")" = "instrument_id,order_id,side,price_ticks,remaining_quant'
     'ity" ] ||\n'
     '    fail "the book export of an empty venue is not just its heading"\n'),
    ('docs/operations.md',
     '| `--recovery ADDRESS:PORT` | none | Where subscribers that have lost their place ask '
     'for a snapshot or a replay, over TCP. Without it there is no recovery service. About 1'
     '00 bytes of memory for each order of `--orders`, per shard. |\n',
     '| `--recovery ADDRESS:PORT` | none | Where subscribers that have lost their place ask '
     'for a snapshot or a replay, over TCP. Without it there is no recovery service. About 1'
     '00 bytes of memory for each order of `--orders`, per shard. |\n'
     '| `--book-export FILE` | none | After a clean shutdown, write every order still restin'
     'g to FILE as CSV: instrument, order id, side, price in ticks, quantity left. FILE must'
     ' not exist. Not written if the venue stopped because its journal failed. |\n'),
]

# What each file must be once its edits are in: the first 16 hex digits of its SHA-256.
FINAL = {
    'tests/e2e/apps_smoke.sh': 'c411ae02b746c444',
    'docs/operations.md': '2f12887e27290412',
}


def digest(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()[:16]


def main():
    results = {}
    done = 0
    odd = []
    for path, want in FINAL.items():
        try:
            with open(path, encoding="utf-8") as handle:
                text = handle.read()
        except OSError as error:
            sys.exit("cannot read %s: %s. Run this from the top of the repository." % (path, error))
        if digest(text) == want:
            done += 1
            continue  # this file already has its edits
        for where, old, new in EDITS:
            if where != path:
                continue
            if text.count(old) != 1:
                sys.exit("%s is not as expected near:\n%s\nNothing was changed. "
                         "Ask for this file in full." % (path, old[:300]))
            text = text.replace(old, new)
        if digest(text) != want:
            odd.append(path)
        results[path] = text
    for path, text in results.items():
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(text)
    print("%d files changed, %d already had their edits" % (len(results), done))
    for path in odd:
        print("note: %s took its edits but is not byte for byte the reference copy. "
              "It differed somewhere else before." % path)


if __name__ == "__main__":
    main()
