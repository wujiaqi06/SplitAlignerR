test_that("compact split ledgers preserve the frozen 9013 scientific records", {
  # Generated from the untouched 0.1.0.9013 installation, commit c50e175.
  # Covers whole-component recovery and source order, absent members, unknown
  # lengths, binary display-root sums, structured UTF-8 labels and 64-bit words.
  frozen <- readRDS(test_path("fixtures", "compact-split-9013.rds"))
  expect_identical(attr(frozen, "source_commit"),
                   "c50e175fbef958d78383442d0250c00dc060e315")
  # These two UTF-8 cases predate explicit encoding marks on public text.
  # Mark only an in-memory expected copy, including nested taxa and dimnames.
  # Exact bytes and missingness must agree before interpreting those known
  # fixture bytes as UTF-8; never normalize the actual result to make it pass.
  legacy_utf8_expected <- function(old, current, context) {
    if (is.character(old)) {
      old_text <- as.vector(old)
      current_text <- as.vector(current)
      expect_identical(is.na(current_text), is.na(old_text), info = context)
      present <- !is.na(old_text)
      expect_true(all(validUTF8(old_text[present])), info = context)
      expect_identical(lapply(current_text[present], charToRaw),
                       lapply(old_text[present], charToRaw), info = context)
      Encoding(old) <- "UTF-8"
    } else if (is.list(old)) {
      for (i in seq_along(old)) {
        old[i] <- list(legacy_utf8_expected(
          old[[i]], current[[i]], paste0(context, "[[", i, "]]")))
      }
    }
    old_attributes <- attributes(old)
    for (attribute in names(old_attributes)) {
      old_attributes[attribute] <- list(legacy_utf8_expected(
        old_attributes[[attribute]], attr(current, attribute, exact = TRUE),
        paste0(context, " attr:", attribute)))
    }
    attributes(old) <- old_attributes
    old
  }
  for (case_name in names(frozen)) {
    case <- frozen[[case_name]]
    for (view in c("whole", "direct")) {
      expected <- case[[view]]
      actual <- align_branches(case$species, case$genes, fusion_view = view)
      for (field in names(expected)) {
        if (case_name %in% c("legacy_utf8", "structured_labels")) {
          expected[[field]] <- legacy_utf8_expected(
            expected[[field]], actual[[field]], paste(case_name, view, field))
        }
        expect_identical(actual[[field]], expected[[field]],
                         info = paste(case_name, view, field))
      }
      # These columns remain public character vectors, including their NA
      # placement, after the internal backing becomes compact and deferred.
      expect_type(actual$state_ledger$projected_split, "character")
      expect_type(actual$composite_ledger$projected_split, "character")
    }
  }
})
