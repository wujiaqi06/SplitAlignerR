test_that("Unicode inline trees and file contents work with warnings as errors", {
  old <- options(warn = 2)
  on.exit(options(old), add = TRUE)
  tip <- intToUtf8(233L)
  reference <- paste0("((", tip, ",B),(C,D));")
  gene <- paste0("((", tip, ":1,B:2):3,(C:4,D:5):6);")
  inline <- align_branches(reference, gene)
  graph_inline <- align_fixed_topology(reference, gene)
  tmp <- tempfile()
  dir.create(tmp)
  on.exit(unlink(tmp, recursive = TRUE), add = TRUE)
  species_file <- file.path(tmp, "reference.nwk")
  gene_file <- file.path(tmp, "genes.nwk")
  writeLines(reference, species_file, useBytes = TRUE)
  writeLines(gene, gene_file, useBytes = TRUE)
  from_files <- align_branches(species_file, gene_file)
  graph_files <- align_fixed_topology(species_file, gene_file)
  expect_identical(from_files$state_matrix, inline$state_matrix)
  expect_identical(from_files$numeric_matrix, inline$numeric_matrix)
  expect_identical(graph_files$numeric_matrix, graph_inline$numeric_matrix)
  expect_true(tip %in% validate_species_tree(reference)$tip_labels)
  # R also accepts explicitly Latin-1-marked strings. They must reach the
  # normal UTF-8 parser without a premature native-path conversion warning.
  latin_reference <- iconv(reference, from = "UTF-8", to = "latin1")
  latin_gene <- iconv(gene, from = "UTF-8", to = "latin1")
  latin <- align_branches(latin_reference, latin_gene)
  expect_identical(latin$state_matrix, inline$state_matrix)
  expect_identical(latin$numeric_matrix, inline$numeric_matrix)
})

test_that("Unicode POSIX filenames retain file-first precedence and provenance", {
  skip_on_os("windows")  # The raw-byte fixture setup is POSIX-specific.
  old <- options(warn = 2)
  on.exit(options(old), add = TRUE)
  tmp <- tempfile()
  dir.create(tmp)
  on.exit(unlink(tmp, recursive = TRUE), add = TRUE)
  tip <- intToUtf8(233L)
  filename <- paste0("((", tip, ",B),(C,D));")
  path <- file.path(tmp, filename)
  # Create the exact UTF-8 filesystem bytes independently of the production
  # path adapter, including when native C cannot represent the filename.
  raw_path <- enc2utf8(path)
  Encoding(raw_path) <- "unknown"
  content <- "((A,B),(C,D));"
  writeLines(content, raw_path, useBytes = TRUE)
  old_wd <- setwd(tmp)
  on.exit(setwd(old_wd), add = TRUE, after = FALSE)
  species <- as_species_newick(filename)
  genes <- as_gene_newicks(filename)
  expect_identical(species$text, content)
  expect_identical(genes$newicks, content)
  # basename() itself performs native filesystem conversion. Compare the
  # correctly marked provenance as text instead of asking base R to transcode
  # that Unicode pathname back into native ASCII.
  source_name <- function(x) tail(strsplit(x, "/", fixed = TRUE)[[1L]], 1L)
  expect_identical(source_name(species$source), filename)
  expect_identical(source_name(genes$source), filename)
  missing <- paste0("missing-", tip, ".nwk")
  expect_error(validate_species_tree(missing), "Tree file does not exist")
  expect_error(align_branches(content, missing), "Tree file does not exist")
  expect_error(validate_species_tree(paste0("(", tip, " B,C);")),
               "Newick parse error")
})

test_that("representable native filenames are not relabelled as UTF-8", {
  skip_on_os("windows")
  previous <- Sys.getlocale("LC_CTYPE")
  on.exit(Sys.setlocale("LC_CTYPE", previous), add = TRUE)
  selected <- suppressWarnings(Sys.setlocale("LC_CTYPE", "en_US.ISO8859-1"))
  skip_if(!nzchar(selected), "Latin-1 locale is not installed")
  old <- options(warn = 2)
  on.exit(options(old), add = TRUE)
  # Native C3 A9 bytes denote two Latin-1 characters; interpreting those
  # same bytes as UTF-8 would turn the filename into a different character.
  name <- paste0("tree-", intToUtf8(c(195L, 169L)), ".nwk")
  tmp <- tempfile()
  dir.create(tmp)
  on.exit(unlink(tmp, recursive = TRUE), add = TRUE)
  path <- file.path(tmp, name)
  writeLines("((A,B),(C,D));", path, useBytes = TRUE)
  species <- as_species_newick(path)
  genes <- as_gene_newicks(path)
  expect_identical(enc2utf8(basename(species$source)), name)
  expect_identical(enc2utf8(basename(genes$source)), name)
})
