# Grey outside the box: fixtures (DRAFT)

Documents for six drafts of 2026-12-23 (problem-tree node sw-5mpc). No recording writes any of them.

- `fill_*`: `orange.crop_outside_fill` v1, the declaration.
- `row_*`: `orange.crop_kept_region` v1, one parsed CSV row.
- `crop_output_*`: `orange.recording_crop_output` v2, which embeds the declaration.
- `counts_*`: `orange.external_recorder.outside_fill` v1, the block with the counts in the recorder summary.
- `summary_*`: `orange.external_recorder.summary` v3, only the fields that version adds or that classify the stream.
- `output_*`: `orange.recording_output` v4, the crop descriptor in `recording_outputs`.

`tools/crop_kept_region_schema_tests.py` checks them with jsonschema, `crop_kept_region_tests` (C++)
with the generated readers and Orange's own reader
(`fill_*`, `row_*` and `counts_*` only; the other three have no generated reader).
