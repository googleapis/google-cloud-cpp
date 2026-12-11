# Updating the golden files

We keep a set of "golden" files to ensure the generator has not changed its
output in unexpected ways. Golden generation is configured under the `golden`
library in `librarian.yaml`. If you need to update these files, run:

```shell
librarian generate golden
```

You can also run the full golden-only CI script (optionally setting `LIBRARIAN`
to a custom `librarian` binary path):

```shell
GENERATE_GOLDEN_ONLY=1 TRIGGER_TYPE=manual \
  ci/cloudbuild/builds/generate-libraries.sh
```

The `generate-libraries` build also runs golden generation and highlights any
changes using `git diff`.

## Keep hand-crafted tests separate from golden files

We write unit tests to verify the generated files work as expected. These tests
are in the `tests/` subdirectory. Do **not** insert hand-crafted code into the
`golden/` subdirectory. That directory does not get the usual creature comforts,
such as automatic code formatting.
