test_that("public Unicode coordinates join to their recovered ledger splits", {
  old <- options(warn = 2)
  on.exit(options(old), add = TRUE)
  beta <- intToUtf8(946L)
  reference <- paste0("(A,B,", beta, ");")
  gene <- paste0("(A:1,B:2,", beta, ":3);")
  tmp <- tempfile()
  dir.create(tmp)
  on.exit(unlink(tmp, recursive = TRUE), add = TRUE)
  ref_path <- file.path(tmp, "reference.nwk")
  gene_path <- file.path(tmp, "gene.nwk")
  writeLines(reference, ref_path, useBytes = TRUE)
  writeLines(paste0("g", gene), gene_path, useBytes = TRUE)
  validated <- validate_species_tree(ref_path)
  for (x in list(align_branches(ref_path, gene_path),
                 align_branches(reference, gene, gene_ids = "g"))) {
    coords <- validated$coordinates
    expect_true(beta %in% validated$tip_labels)
    expect_true(beta %in% c(unlist(coords$side_a_taxa),
                            unlist(coords$side_b_taxa)))
    joined <- match(x$state_ledger$projected_split, coords$canonical_split)
    expect_identical(sort(joined), seq_len(3L))
    expect_identical(x$primitive_coordinates, coords)
    expect_identical(x$support_newick, reference)
    expect_identical(x$coordinate_table$canonical_reference_split,
                     coords$canonical_split)
    expect_identical(x$gene_provenance$retained_taxa[[1L]], c("A", "B", beta))
    expect_identical(x$gene_provenance$retained_taxa_key,
                     paste0("RT1:3:1:A:1:B:2:", beta))
  }
})

test_that("public Unicode text retains character meaning in all result fields", {
  # In native C, unmarked UTF-8 bytes must not silently become different R
  # strings. Test actual public values, without normalizing the actual result.
  # Frozen scientific-record tests separately enforce exact expected bytes.
  beta <- intToUtf8(946L)
  reference <- paste0("((A,B),C,(D,", beta, "));")
  genes <- c(full = paste0("((A:1,B:2):3,C:4,(D:5,", beta, ":6):7);"),
             missing = paste0("((A:1,B:2):3,D:4,", beta, ":5);"))
  validate_text <- function(value) {
    if (is.character(value)) {
      known_utf8 <- value
      marks <- Encoding(known_utf8)
      marks[marks == "unknown"] <- "UTF-8"
      if (length(known_utf8)) Encoding(known_utf8) <- marks
      expect_identical(value, known_utf8)
    } else if (is.list(value)) {
      for (part in value) validate_text(part)
    }
  }
  validated <- validate_species_tree(reference)
  x <- align_branches(reference, genes)
  validate_text(validated)
  validate_text(x)
  # Explicitly labelled Latin-1 IDs must be converted, not just relabelled.
  id <- iconv(paste0("gene_", intToUtf8(233L)), from = "UTF-8", to = "latin1")
  named <- align_branches(reference, genes[[1L]], gene_ids = id)
  expect_identical(rownames(named$state_matrix), enc2utf8(id))
  expect_identical(named$gene_provenance$gene_id, enc2utf8(id))
  validate_text(named)
})
