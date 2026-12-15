#!/usr/bin/env python3
"""Generate synthetic CSV files with identical prefixes at every scale."""

import argparse
import csv
import random
from datetime import datetime, timedelta, timezone
from pathlib import Path

FIRST_NAMES = ("Alex", "Priya", "Sam", "Avery", "Ravi", "Jordan", "Mei", "Maya")
LAST_NAMES = ("Shah", "Kim", "Patel", "Silva", "Smith", "Chen", "Garcia", "Brown")
LOCATIONS = (
    ("Mumbai", "India"),
    ("Bengaluru", "India"),
    ("London", "United Kingdom"),
    ("Toronto", "Canada"),
    ("Taipei", "Taiwan"),
    ("Lisbon", "Portugal"),
)
FIELDS = ("id", "name", "email", "age", "city", "country", "created_at", "updated_at", "status")
SIZES = (10_000, 100_000, 500_000, 1_000_000)
EPOCH = datetime(2020, 1, 1, tzinfo=timezone.utc)


def generate(path, size, seed):
    rng = random.Random(seed)
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(FIELDS)
        for user_id in range(1, size + 1):
            first = rng.choices(FIRST_NAMES, weights=(24, 19, 15, 13, 10, 8, 6, 5))[0]
            last = rng.choices(LAST_NAMES, weights=(22, 18, 16, 12, 10, 9, 7, 6))[0]
            city, country = rng.choices(LOCATIONS, weights=(32, 24, 16, 12, 9, 7))[0]
            age = int(rng.triangular(18, 85, 31))
            created = EPOCH + timedelta(seconds=rng.randrange(5 * 365 * 86400))
            updated = created + timedelta(seconds=rng.randrange(90 * 86400))
            status = rng.choices(("active", "inactive", "suspended"), weights=(86, 12, 2))[0]
            writer.writerow((
                user_id, f"{first} {last}",
                f"{first.lower()}.{last.lower()}.{user_id}@example.test",
                age, city, country, created.isoformat(), updated.isoformat(), status,
            ))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--rows", choices=SIZES, type=int, action="append")
    parser.add_argument("--seed", default=1729, type=int)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for size in args.rows or SIZES:
        generate(args.output / f"users-{size}.csv", size, args.seed)


if __name__ == "__main__":
    main()
