# SplitAlignerR

**Make a gene-by-branch table from your species tree and gene trees in R.**

Start by running the supplied example below. Then change three paths to use
your own data. You do not need to choose an algorithm or read the methods first.
This guide uses the published **0.1.0.9016 development prerelease**.

<a id="installation"></a>

## 1. Install

Use a recent version of [R](https://cran.r-project.org/). You can paste all R
commands below into the R console or an RStudio script.

The package contains C++ code. Before installing it:

| Computer | What to install |
|---|---|
| Windows | [Rtools](https://cran.r-project.org/bin/windows/Rtools/) matching your R version. |
| Mac | In Terminal, run `xcode-select --install` if the Xcode Command Line Tools are not already installed. |
| Linux | R development tools and a C++17 compiler. On Debian/Ubuntu, run `sudo apt-get install r-base-dev build-essential` in Terminal. |

Then run this in R. Internet access is required; missing R dependencies are
installed automatically.

```r
install.packages("remotes", repos = "https://cloud.r-project.org")
remotes::install_github("wujiaqi06/SplitAlignerR@v0.1.0.9016",
                        upgrade = "never")
library(SplitAlignerR)
packageVersion("SplitAlignerR")
```

The version should be `0.1.0.9016`.

## 2. Download the example files

This published example has a 302-species reference tree and seven gene trees.
It is a small sample, not the full 2,275-gene dataset. Run steps 2 and 3 in the same R session and working folder. If you restart R, return to that folder first or use full file paths. Run this block in R:

```r
dir.create("SplitAlignerR-example", showWarnings = FALSE)
example_url <- paste0(
  "https://raw.githubusercontent.com/wujiaqi06/SplitAligner/",
  "v2.0.0-rc.1/examples/302mammal/input/"
)
download.file(paste0(example_url, "speciesTree302.nwk"),
              "SplitAlignerR-example/species.nwk", mode = "wb")
download.file(paste0(example_url, "free_tree.examples.nwk"),
              "SplitAlignerR-example/genes.nwk", mode = "wb")
```

## 3. Run and save the tables

Keep the first three paths as written for the example. Copy and run the whole
block. It creates a new results folder; existing results are not replaced.

```r
species_file <- "SplitAlignerR-example/species.nwk"
gene_file <- "SplitAlignerR-example/genes.nwk"
output_dir <- "SplitAlignerR-example/results"

library(SplitAlignerR)
# Create a new results folder without replacing an existing one.
if (dir.exists(output_dir)) stop("Choose a new output_dir; this folder already exists.")
dir.create(output_dir, recursive = TRUE)

# Run the analysis using your species tree and gene trees.
result <- align_branches(species_file, gene_file)

# Save branch_lengths.tsv: lengths for each gene, including fusion-group columns.
write.table(data.frame(gene_id = rownames(result$numeric_matrix),
                       result$numeric_matrix, check.names = FALSE),
            file.path(output_dir, "branch_lengths.tsv"),
            sep = "\t", quote = FALSE, row.names = FALSE, na = "NA")

# Save branch_states.tsv: the status of each original branch in each gene.
write.table(data.frame(gene_id = rownames(result$state_matrix),
                       result$state_matrix, check.names = FALSE),
            file.path(output_dir, "branch_states.tsv"),
            sep = "\t", quote = FALSE, row.names = FALSE)

# Save branch_columns.tsv: look up which branch or group each column represents.
write.table(result$coordinate_table[c("coordinate_id", "coordinate_type",
                                      "canonical_reference_split", "member_text")],
            file.path(output_dir, "branch_columns.tsv"),
            sep = "\t", quote = FALSE, row.names = FALSE)

# Save result.rds: keep the complete R result to load again later.
save_splitaligner_result(result, file.path(output_dir, "result.rds"))

# Show how many genes and branch columns were produced.
c(genes = nrow(result$numeric_matrix),
  original_branches = ncol(result$state_matrix),
  all_length_columns = ncol(result$numeric_matrix))

# Show the full path to your results folder.
normalizePath(output_dir)
```

For the supplied files, the final counts should be **7 genes, 601 original
branches, and 701 length columns**. R also prints the full path to your results
folder.

**Open `branch_lengths.tsv` to see the matrix.** It is tab-separated and can be
opened in a spreadsheet program or read into R. The first column is the gene
ID; the remaining columns contain lengths. Do not replace `NA` with zero.

| File in the results folder | What it is for |
|---|---|
| `branch_lengths.tsv` | The length table, including additional fusion-group columns named `F[...]`. |
| `branch_states.tsv` | A status for each original branch, including the reason its length is unavailable. |
| `branch_columns.tsv` | Look up a column ID to identify its reference branch or group members. |
| `result.rds` | The complete R result, including the records behind the tables. Keep it with the exported files. |

To read the length table into R later:

```r
lengths <- read.delim(file.path(output_dir, "branch_lengths.tsv"),
                      row.names = 1, check.names = FALSE)
dim(lengths)
```

For this example, `dim(lengths)` returns `7 701`.

## 4. Run your own data

Change **only the first three lines** of the run block:

- `species_file`: the path to your reference species-tree file.
- `gene_file`: the path to your gene-tree file.
- `output_dir`: a new folder for this analysis.

Then run that entire block again. Use full paths if the files are elsewhere,
for example `"C:/mydata/genes.nwk"` on Windows or
`"/Users/me/mydata/genes.nwk"` on Mac. Use forward slashes `/` in Windows R
paths. You do not need to download the example again.

Your files must be plain text:

| Input | Required format |
|---|---|
| Species tree | One Newick tree ending in `;`. |
| Gene trees | One record per line, without a header: a unique gene ID immediately followed by its Newick tree, ending in `;`. For example: `gene1((A:0.1,B:0.2):0.3,C:0.4);` |

Gene IDs may use letters, numbers, `.`, `_`, and `-`. Taxon names must match
the species tree exactly. A gene may omit species, but it must not contain
species absent from the reference. Supply gene-tree branch lengths if you want
numeric lengths in the output. The program does not estimate them from sequence
alignments. The default workflow treats the trees as unrooted.

For gene trees estimated under the reference topology, you can add
`mode = "fixed"` to `align_branches(species_file, gene_file)`. Otherwise, use
the default shown above.

## Larger datasets

If the full result is too large for memory, use batches. Set the same three
path variables, then use this block **instead of** the alignment and exports
in step 3. Choose a new output folder for the new analysis.

```r
library(SplitAlignerR)
dir.create(output_dir, recursive = TRUE, showWarnings = FALSE)

# Process 32 genes at a time and save the results on disk.
panel <- align_panel_to_disk(species_file, gene_file,
                            file.path(output_dir, "panel"), batch_size = 32L)

# Save panel_lengths.tsv: lengths for each gene, including fusion-group columns.
export_panel_matrix(panel, file.path(output_dir, "panel_lengths.tsv"),
                    include_fusions = TRUE)

# Save panel_states.tsv: the status of each original branch in each gene.
export_panel_matrix(panel, file.path(output_dir, "panel_states.tsv"),
                    component = "free_state")

# Show the full path to your results folder.
normalizePath(output_dir)
```

Open `panel_lengths.tsv` for the exported matrix. Keep the `panel` directory.
Reduce `batch_size` if necessary. Existing panel folders and export files are
not overwritten.

## If something goes wrong

| Message or problem | What to check |
|---|---|
| Compiler or build tools missing during installation | Complete the Windows, Mac, or Linux prerequisite in step 1, restart R, and retry. |
| File does not exist | Check the full path, spelling, and filename extension. |
| Taxa absent from the reference | Compare species names in the two files, including capital letters and underscores. |
| Output folder or file already exists | Change `output_dir` to a new folder. |
| R runs out of memory | Use the batch workflow above. |

## Citation and license

This development prerelease is not covered by the `v0.1.0` RECERT decision.
To reproduce that archived release only, use
`remotes::install_github("wujiaqi06/SplitAlignerR@v0.1.0")`.

Please cite Wu J. (2026), *SplitAligner: A Gene-Species Tree Reconciliation
Framework Using Split-Based Branch Mapping*,
[bioRxiv](https://doi.org/10.64898/2026.02.24.707838).

SplitAlignerR is licensed under GPL-3; the bundled SplitAlignerFast core is MIT
licensed. The license files are included in the package.

The shared SplitAlignerFast core benefited from [Chao Zhang’s](https://github.com/chaoszhang) technical help and his `fastSplitAligner.py` implementation.
