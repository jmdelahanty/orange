# Grey outside the box: fixtures (DRAFT)

Documents for three drafts of 2026-12-23 (problem-tree node sw-5mpc). No recording writes any of them.

- `fill_*`: `orange.crop_outside_fill` v1, the declaration.
- `row_*`: `orange.crop_kept_region` v1, one parsed CSV row.
- `crop_output_*`: `orange.recording_crop_output` v2, which embeds the declaration.

`tools/crop_kept_region_schema_tests.py` checks them with jsonschema, `crop_kept_region_tests` (C++)
with the generated readers and Orange's own reader.
