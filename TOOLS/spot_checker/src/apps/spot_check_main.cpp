// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 MasakatsuFunaki
//
// Part of VN_TRANSLATE.  Licensed under GPL-3.0-or-later; see LICENSE.
// Not licensed for use as training data for machine learning or generative
// AI systems; text and data mining rights are reserved.  See NOTICE.

#include "checker/interval_translator.h"
#include "checker/spot_checker.h"
#include "client/ollama_client.h"
#include "client/ollama_path_resolver.h"
#include "common/utf8_text.h"
#include "common/win32_cli_env.h"
#include "ports/clock_and_logger.h"
#include "ports/file_store.h"

#include <boost/program_options.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace po = boost::program_options;

namespace {

constexpr int kExitSuccess = 0;
constexpr int kExitFailure = 1;
constexpr int kMinWindowSize = 1;
constexpr double kMinExclusiveConfidence = 0.0;
constexpr double kMaxInclusiveConfidence = 1.0;
constexpr double kMinBudgetEur = 0.0;
constexpr std::size_t kMaxLoggedHotspots = 5;
constexpr std::size_t kMaxLoggedScanHScenes = 10;
constexpr std::size_t kMaxPreviewCodepoints = 28;
constexpr std::size_t kDensityFormatBufferSize = 32;
constexpr std::size_t kCostFormatBufferSize = 96;
constexpr std::size_t kHotspotLogBufferSize = 256;

std::string format_console_preview(std::string_view text) {
    std::string out;
    std::size_t idx = 0;
    std::size_t count = 0;
    bool truncated = false;
    while (idx < text.size()) {
        const char32_t cp = spot_checker::utf8_next(text, idx);
        if (count >= kMaxPreviewCodepoints) {
            truncated = true;
            break;
        }
        if (cp == U'\r') {
            continue;
        }
        if (cp == U'\n') {
            out += "\\n";
        } else {
            spot_checker::append_utf8(out, cp);
        }
        ++count;
    }
    if (truncated) {
        out += "...";
    }
    return out;
}

}  // namespace

int main() {
    spot_checker::lower_process_priority();
    spot_checker::setup_console_utf8();

    std::string game_name_arg;
    std::string game_dir_arg;
    std::string mode_arg = "hotspot";
    int offset = 0;
    bool scan_only = false;
    bool dry_run = false;
    bool apply_only = false;
    bool dump_h_scenes = false;
    std::string local_llm_arg;
    std::string intervals_arg;
    std::string local_model_arg;
    std::string out_path;
    std::string model_arg{spot_checker::kDefaultModel};
    std::string thinking_level_arg{spot_checker::kDefaultThinkingLevel};
    int radar_calls = static_cast<int>(spot_checker::kDefaultRadarCalls);
    int window_size = static_cast<int>(spot_checker::kDefaultWindowSize);
    int max_windows = static_cast<int>(spot_checker::kDefaultMaxWindows);
    double max_budget_eur = spot_checker::kDefaultMaxBudgetEur;
    double z_threshold = spot_checker::kDefaultZThreshold;
    double min_confidence = spot_checker::kDefaultMinConfidence;
    bool lock_non_suspects = false;
    bool include_h_scenes = false;
    bool fix_punctuation = false;

    po::options_description desc("01_spot_check options");
    desc.add_options()
        ("help,h", "show this help message and exit")
        ("game", po::value(&game_name_arg),
         "game folder name relative to <repo_root>")
        ("game-dir", po::value(&game_dir_arg),
         "explicit path to target <game_dir>")
        ("mode", po::value(&mode_arg)->default_value("hotspot"),
         "selection mode: 'hotspot' (statistical KDE+CUSUM+NMS) or 'linear'")
        ("offset", po::value(&offset)->default_value(0),
         "starting translatable entry index (0-based; implies linear mode when --mode is defaulted)")
        ("scan-only", po::bool_switch(&scan_only),
         "run offline statistical OLS + hotspot scan with 0 API calls and 0 writes inside <game_dir>")
        ("dry-run", po::bool_switch(&dry_run),
         "write argon_spot_check.json only without modifying translated_text.json, caches, or .enc")
        ("apply", po::bool_switch(&apply_only),
         "apply saved argon_spot_check.json to translated_text.json, caches, and .enc (0 API calls)")
        ("dump-h-scenes", po::bool_switch(&dump_h_scenes),
         "detect sustained H-scene intervals offline (0 API calls) and dump per-interval JSONs to <game_dir>/script_output/h_scenes/ (override with --out)")
        ("local-llm", po::value(&local_llm_arg),
         "offline local Ollama bundle dir, models/ dir, ollama.exe, manifest file, or http://host:port URL (0 cloud calls; use with --intervals)")
        ("intervals", po::value(&intervals_arg),
         "directory (relative or absolute) containing dumped h_scene_*.json intervals to translate into <intervals>/translated_intervals/")
        ("local-model", po::value(&local_model_arg),
         "optional local Ollama model identifier override (only needed when multiple models are installed)")
        ("out", po::value(&out_path),
         "override output path for argon_spot_check.json, --scan-only report, or --dump-h-scenes directory")
        ("model",
         po::value(&model_arg)->default_value(
             std::string(spot_checker::kDefaultModel)),
         "Gemini model identifier ('argon' models disallowed; changing --model re-queues previously blocked spans)")
        ("thinking-level",
         po::value(&thinking_level_arg)->default_value(
             std::string(spot_checker::kDefaultThinkingLevel)),
         "Gemini thinking level: MINIMAL, LOW, MEDIUM, HIGH (or empty for budget fallback)")
        ("radar-calls",
         po::value(&radar_calls)->default_value(
             static_cast<int>(spot_checker::kDefaultRadarCalls)),
         "Stage 1 packed Radar calls (6 candidate passages per call)")
        ("window",
         po::value(&window_size)->default_value(
             static_cast<int>(spot_checker::kDefaultWindowSize)),
         "target lines per window (>= 1)")
        ("max-windows",
         po::value(&max_windows)->default_value(
             static_cast<int>(spot_checker::kDefaultMaxWindows)),
         "maximum Stage 2 windows to check per run (0 = all)")
        ("max-budget-eur",
         po::value(&max_budget_eur)->default_value(
             spot_checker::kDefaultMaxBudgetEur),
         "maximum estimated EUR spend for this run (0 = unlimited; stops cleanly with checkpoint saved)")
        ("z-threshold",
         po::value(&z_threshold)->default_value(spot_checker::kDefaultZThreshold),
         "minimum statistical Z-score for hotspot windows")
        ("min-confidence",
         po::value(&min_confidence)->default_value(
             spot_checker::kDefaultMinConfidence),
         "minimum LLM confidence in (0.0, 1.0] required to accept a proposed fix")
        ("lock-non-suspects", po::bool_switch(&lock_non_suspects),
         "lock lines without statistical weakness flags as read-only context")
        ("include-h-scenes", po::bool_switch(&include_h_scenes),
         "include H-scene lines and windows (skipped by default)")
        ("fix-punctuation", po::bool_switch(&fix_punctuation),
         "enable punctuation, romaji-note, and bracket scoring/fixes");

    const std::vector<std::string> utf8_args = spot_checker::process_utf8_args();

    po::variables_map vm;
    try {
        const auto parsed = po::command_line_parser(utf8_args).options(desc).run();
        const auto stray =
            po::collect_unrecognized(parsed.options, po::include_positional);
        if (!stray.empty()) {
            std::cerr << "[ERROR] unexpected argument '" << stray.front()
                      << "'\n\n"
                      << desc << std::endl;
            return kExitFailure;
        }
        po::store(parsed, vm);
        if (vm.count("help") > 0) {
            std::cout << desc << std::endl;
            return kExitSuccess;
        }
        po::notify(vm);
    } catch (const po::error& err) {
        std::cerr << "[ERROR] " << err.what() << "\n\n" << desc << std::endl;
        return kExitFailure;
    }

    const bool has_local_llm = vm.count("local-llm") > 0;
    const bool has_intervals = vm.count("intervals") > 0;
    const bool has_local_model = vm.count("local-model") > 0;

    if (has_local_llm || has_intervals || has_local_model) {
        if (!has_local_llm || !has_intervals) {
            if (has_local_model && !has_local_llm && !has_intervals) {
                std::cerr << "[ERROR] --local-model requires --local-llm <path> "
                             "and --intervals <dir>\n";
            } else {
                std::cerr << "[ERROR] --local-llm <path> and --intervals <dir> "
                             "must be specified together\n";
            }
            return kExitFailure;
        }
        if (scan_only || dry_run || apply_only || dump_h_scenes) {
            std::cerr << "[ERROR] --local-llm/--intervals cannot be combined "
                         "with --scan-only, --dry-run, --apply, or "
                         "--dump-h-scenes\n";
            return kExitFailure;
        }
        if (vm.count("game") > 0 || vm.count("game-dir") > 0) {
            std::cerr << "[ERROR] --game and --game-dir cannot be combined "
                         "with --local-llm/--intervals\n";
            return kExitFailure;
        }
        if (vm.count("out") > 0) {
            std::cerr << "[ERROR] --out cannot be combined with "
                         "--local-llm/--intervals (output is always written to "
                         "<intervals>/translated_intervals/)\n";
            return kExitFailure;
        }
        if (!vm["model"].defaulted()) {
            std::cerr << "[ERROR] --model is for cloud Gemini runs; use "
                         "--local-model <name> with --local-llm\n";
            return kExitFailure;
        }
        if (!vm["max-budget-eur"].defaulted()) {
            std::cerr << "[ERROR] --max-budget-eur is for cloud Gemini runs "
                         "and cannot be combined with --local-llm/--intervals\n";
            return kExitFailure;
        }
        if (has_local_model &&
            spot_checker::trim_ascii_view(local_model_arg).empty()) {
            std::cerr << "[ERROR] --local-model must not be empty\n";
            return kExitFailure;
        }

        const std::filesystem::path repo_root = spot_checker::find_repo_root();
        std::error_code cwd_ec;
        const std::filesystem::path cwd =
            std::filesystem::current_path(cwd_ec);
        const std::filesystem::path resolved_intervals =
            spot_checker::resolve_cli_path(intervals_arg, cwd, repo_root);
        if (resolved_intervals.empty()) {
            std::cerr << "[ERROR] --intervals path must not be empty\n";
            return kExitFailure;
        }

        spot_checker::DiskFileStore file_store;
        if (!file_store.exists(resolved_intervals) ||
            !file_store.is_directory(resolved_intervals)) {
            std::cerr << "[ERROR] intervals directory does not exist or is not "
                         "a directory: "
                      << spot_checker::wide_to_utf8(
                             resolved_intervals.wstring())
                      << "\n";
            return kExitFailure;
        }

        spot_checker::OllamaPathResolverOptions resolver_opts;
        resolver_opts.cwd = cwd;
        resolver_opts.repo_root = repo_root;
        const auto spec_res =
            spot_checker::resolve_local_llm_spec(local_llm_arg, resolver_opts);
        if (!spec_res.is_ok()) {
            std::cerr << "[ERROR] " << spec_res.error_message() << "\n";
            return kExitFailure;
        }

        spot_checker::ConsoleLogSink log;
        const auto start_time = std::chrono::steady_clock::now();

        spot_checker::OllamaClientOptions ollama_opts;
        ollama_opts.spec = spec_res.value();
        ollama_opts.requested_model = local_model_arg;
        ollama_opts.chat_options.num_predict = 0;
        ollama_opts.log_sink = &log;

        auto client_res =
            spot_checker::OllamaClient::create(std::move(ollama_opts));
        if (!client_res.is_ok()) {
            std::cerr << "[ERROR] " << client_res.error_message() << std::endl;
            return kExitFailure;
        }
        spot_checker::OllamaClient& ollama_client = client_res.value();

        spot_checker::IntervalTranslateOptions tr_opts;
        tr_opts.local_model = ollama_client.resolved_model();

        spot_checker::IntervalTranslatorDependencies tr_deps;
        tr_deps.transport = &ollama_client;
        tr_deps.file_store = &file_store;
        tr_deps.log_sink = &log;

        auto tr_res = spot_checker::IntervalTranslator::create(
            std::move(tr_opts), tr_deps);
        if (!tr_res.is_ok()) {
            std::cerr << "[ERROR] " << tr_res.error_message() << std::endl;
            return kExitFailure;
        }

        log.info("Intervals source:    " +
                 spot_checker::wide_to_utf8(resolved_intervals.wstring()));
        log.info("Local LLM model:     " + ollama_client.resolved_model());

        const auto run_res =
            tr_res.value().translate_intervals(resolved_intervals);
        if (!run_res.is_ok()) {
            std::cerr << "[ERROR] " << run_res.error_message() << std::endl;
            return kExitFailure;
        }
        const auto& rep = run_res.value();
        const double elapsed_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          start_time)
                .count();

        log.info("Translated output:   " + rep.output_dir);
        log.info("Intervals complete:  " +
                 std::to_string(rep.intervals_translated) + "/" +
                 std::to_string(rep.total_intervals) + " (" +
                 std::to_string(rep.lines_translated) + "/" +
                 std::to_string(rep.total_lines) + " lines, failed=" +
                 std::to_string(rep.lines_failed) + ", calls=" +
                 std::to_string(rep.token_usage.api_calls) + ", elapsed " +
                 std::to_string(elapsed_s) + "s)");
        return kExitSuccess;
    }

    if (!game_name_arg.empty() && !game_dir_arg.empty()) {
        std::cerr << "[ERROR] --game and --game-dir are mutually exclusive\n";
        return kExitFailure;
    }

    const std::string resolved_dir = spot_checker::resolve_game_dir(
        game_dir_arg, game_name_arg, spot_checker::find_repo_root());
    if (resolved_dir.empty()) {
        std::cerr << "[ERROR] either --game <name> or --game-dir <path> is required\n\n"
                  << desc << std::endl;
        return kExitFailure;
    }

    const int exclusive_actions =
        (scan_only ? 1 : 0) + (dry_run ? 1 : 0) + (apply_only ? 1 : 0) +
        (dump_h_scenes ? 1 : 0);
    if (exclusive_actions > 1) {
        std::cerr << "[ERROR] --scan-only, --dry-run, --apply, and "
                     "--dump-h-scenes are mutually exclusive\n";
        return kExitFailure;
    }

    if (mode_arg != "hotspot" && mode_arg != "linear") {
        std::cerr << "[ERROR] --mode must be 'hotspot' or 'linear' (got '"
                  << mode_arg << "')\n";
        return kExitFailure;
    }

    if (offset < 0 || window_size < kMinWindowSize || radar_calls < 0 ||
        max_windows < 0) {
        std::cerr << "[ERROR] --offset, --radar-calls, and --max-windows must be >= 0 "
                     "and --window must be >= 1\n";
        return kExitFailure;
    }

    if (!std::isfinite(z_threshold)) {
        std::cerr << "[ERROR] --z-threshold must be a finite number\n";
        return kExitFailure;
    }

    if (!std::isfinite(min_confidence) ||
        min_confidence <= kMinExclusiveConfidence ||
        min_confidence > kMaxInclusiveConfidence) {
        std::cerr << "[ERROR] --min-confidence must be in (0.0, 1.0]\n";
        return kExitFailure;
    }

    if (!std::isfinite(max_budget_eur) || max_budget_eur < kMinBudgetEur) {
        std::cerr << "[ERROR] --max-budget-eur must be finite and >= 0.0\n";
        return kExitFailure;
    }

    const std::string trimmed_model = spot_checker::trim_ascii(model_arg);
    if (trimmed_model.empty()) {
        std::cerr << "[ERROR] --model must not be empty\n";
        return kExitFailure;
    }
    if (vn::llm::is_disallowed_model(model_arg)) {
        try {
            vn::llm::ensure_supported_model(model_arg);
        } catch (const vn::llm::LlmError& err) {
            std::cerr << "[ERROR] " << err.what() << "\n";
            return kExitFailure;
        }
        std::cerr << "[ERROR] disallowed --model '" << trimmed_model
                  << "': argon models are disabled in this repository\n";
        return kExitFailure;
    }

    if (!spot_checker::is_valid_thinking_level(thinking_level_arg)) {
        std::cerr << "[ERROR] --thinking-level must be MINIMAL, LOW, MEDIUM, "
                     "HIGH, or empty (got '"
                  << thinking_level_arg << "')\n";
        return kExitFailure;
    }
    const std::string normalized_thinking_level =
        spot_checker::normalize_thinking_level(thinking_level_arg);

    spot_checker::SpotCheckConfig cfg;
    cfg.game_dir = resolved_dir;
    cfg.mode = spot_checker::SpotCheckMode::Hotspot;
    if (mode_arg == "linear" ||
        (!vm["offset"].defaulted() && vm["mode"].defaulted())) {
        cfg.mode = spot_checker::SpotCheckMode::Linear;
    }
    cfg.z_threshold = z_threshold;
    cfg.min_confidence = min_confidence;
    cfg.review_all_in_window = !lock_non_suspects;
    cfg.skip_h_scenes = !include_h_scenes;
    cfg.fix_punctuation = fix_punctuation;
    cfg.auto_apply = !dry_run && !scan_only && !dump_h_scenes;
    cfg.scan_only = scan_only;
    cfg.dump_h_scenes = dump_h_scenes;
    cfg.radar_calls = static_cast<std::size_t>(radar_calls);
    cfg.offset = static_cast<std::size_t>(offset);
    cfg.window_size = static_cast<std::size_t>(window_size);
    cfg.max_windows = static_cast<std::size_t>(max_windows);
    cfg.max_budget_eur = max_budget_eur;
    cfg.out_path = out_path;
    cfg.model = trimmed_model;
    cfg.thinking_level = normalized_thinking_level;

    spot_checker::ConsoleLogSink log;
    const auto start_time = std::chrono::steady_clock::now();

    auto checker_res = spot_checker::SpotChecker::create(cfg);
    if (!checker_res.is_ok()) {
        std::cerr << "[ERROR] " << checker_res.error_message() << std::endl;
        return kExitFailure;
    }
    spot_checker::SpotChecker& checker = checker_res.value();

    log.info("Game directory:      " + checker.config().game_dir);
    if (dump_h_scenes) {
        log.info("Corpus source:       " + checker.corpus_source_path());
        log.info("Corpus entries:      " +
                 std::to_string(checker.entries().size()));
        log.info("H-scene dump dir:    " + checker.output_json_path());

        const auto dump_res = checker.dump_h_scenes();
        if (!dump_res.is_ok()) {
            std::cerr << "[ERROR] " << dump_res.error_message() << std::endl;
            return kExitFailure;
        }
        const auto& dump = dump_res.value();
        const double elapsed_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          start_time)
                .count();
        log.info("H-scene intervals:   " +
                 std::to_string(dump.intervals.size()) + " (" +
                 std::to_string(dump.h_scene_total_lines) + " lines, elapsed " +
                 std::to_string(elapsed_s) + "s)");
        if (dump.stale_files_removed > 0U) {
            log.info("Stale files removed: " +
                     std::to_string(dump.stale_files_removed));
        }
        for (const auto& iv : dump.intervals) {
            char density_buf[kDensityFormatBufferSize]{};
            std::snprintf(density_buf, sizeof(density_buf), "%.2f",
                          iv.cue_density);
            log.info("  #" + std::to_string(iv.interval_index) + " [" +
                     iv.script_name + "] entries=" +
                     std::to_string(iv.entry_index_start) + ".." +
                     std::to_string(iv.entry_index_end_inclusive) + " (" +
                     std::to_string(iv.line_count) + " lines, cues=" +
                     std::to_string(iv.active_cue_lines) + ", anchors=" +
                     std::to_string(iv.anchor_lines) + ", density=" +
                     density_buf + ") -> " + iv.filename);
            log.print("    FIRST: " + format_console_preview(iv.first_jp));
            log.print("    LAST:  " + format_console_preview(iv.last_jp));
        }
        return kExitSuccess;
    }

    log.info("Translatable lines:  " +
             std::to_string(checker.entries().size()));
    log.info("Spot-check file:     " +
             (checker.output_json_path().empty()
                  ? std::string("(none -- in-memory scan)")
                  : checker.output_json_path()));

    if (apply_only) {
        const auto applied_res = checker.apply_improvements();
        if (!applied_res.is_ok()) {
            std::cerr << "[ERROR] " << applied_res.error_message() << std::endl;
            return kExitFailure;
        }
        const auto& applied = applied_res.value();
        log.info("Improvements loaded: " +
                 std::to_string(applied.improvements_loaded));
        log.info("Script rows updated: " +
                 std::to_string(applied.script_entries_updated));
        log.info("Cache rows updated:  " +
                 std::to_string(applied.cache_entries_updated));
        return kExitSuccess;
    }

    const auto report_res = checker.run();
    if (!report_res.is_ok()) {
        std::cerr << "[ERROR] " << report_res.error_message() << std::endl;
        return kExitFailure;
    }
    const auto& report = report_res.value();
    const double elapsed_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                      start_time)
            .count();

    if (cfg.mode == spot_checker::SpotCheckMode::Hotspot || cfg.scan_only) {
        char ols_buf[kHotspotLogBufferSize];
        std::snprintf(
            ols_buf, sizeof(ols_buf),
            "OLS regression:      slope=%.3f intercept=%.3f sigma=%.3f (%s)",
            report.ols_slope, report.ols_intercept, report.ols_sigma,
            report.ols_valid ? "valid" : "fallback");
        log.info(ols_buf);
        log.info("Hotspots detected:   " +
                 std::to_string(report.hotspots_detected));
        const std::size_t limit = std::min<std::size_t>(
            kMaxLoggedHotspots, report.ranked_hotspots.size());
        for (std::size_t i = 0; i < limit; ++i) {
            const auto& hw = report.ranked_hotspots[i];
            char buf[kHotspotLogBufferSize];
            std::snprintf(
                buf, sizeof(buf),
                "  Hotspot #%zu: offset=%zu len=%zu Z=%.2f peak_line=%zu "
                "(score=%.1f, %s)",
                i + 1, hw.offset, hw.length, hw.z_score, hw.peak_index,
                hw.peak_line_score, hw.dominant_signal.c_str());
            log.info(buf);
        }
        if (cfg.scan_only) {
            log.info("H-scene intervals:   " +
                     std::to_string(report.h_scene_spans.size()));
            const std::size_t h_limit = std::min<std::size_t>(
                kMaxLoggedScanHScenes, report.h_scene_spans.size());
            const auto& all_entries = checker.entries();
            for (std::size_t i = 0; i < h_limit; ++i) {
                const auto& [h_off, h_len] = report.h_scene_spans[i];
                if (h_off >= all_entries.size() || h_len == 0U) {
                    continue;
                }
                const std::size_t h_last =
                    h_off + std::min(h_len, all_entries.size() - h_off) - 1U;
                log.info("  H-scene #" + std::to_string(i + 1U) + ": [" +
                         all_entries[h_off].script_name + "] entries=" +
                         std::to_string(all_entries[h_off].entry_index) + ".." +
                         std::to_string(all_entries[h_last].entry_index) +
                         " (global=" + std::to_string(h_off) + ".." +
                         std::to_string(h_last + 1U) + ", " +
                         std::to_string(h_len) + " lines)");
            }
        }
    }

    log.info("Windows checked:     " + std::to_string(report.windows_checked));
    log.info("Lines in windows:    " + std::to_string(report.lines_checked));
    if (report.windows_blocked > 0) {
        std::string spans_desc;
        for (std::size_t i = 0; i < report.blocked_spans.size(); ++i) {
            if (i > 0) {
                spans_desc += ", ";
            }
            const auto& [span_off, span_len] = report.blocked_spans[i];
            spans_desc += "[" + std::to_string(span_off) + ".." +
                          std::to_string(span_off + span_len) + ")";
        }
        log.warn("Windows blocked:     " +
                 std::to_string(report.windows_blocked) + " (" +
                 std::to_string(report.lines_blocked) + " lines): " +
                 spans_desc);
    }
    log.info("Suspects unlocked:   " +
             std::to_string(report.editable_lines_unlocked));
    log.info("Rejected by gate:    " +
             std::to_string(report.candidates_rejected_by_validator));
    const double run_eur = spot_checker::estimate_spot_check_cost_eur(
        report.run_token_usage, cfg.model);
    const double total_eur = spot_checker::estimate_spot_check_cost_eur(
        report.token_usage, cfg.model);
    char cost_buf[kCostFormatBufferSize]{};
    std::snprintf(cost_buf,
                  sizeof(cost_buf),
                  ", run EUR %.4f, total EUR %.4f",
                  run_eur,
                  total_eur);
    log.info("API calls made:      " +
             std::to_string(report.token_usage.api_calls) +
             " (prompt=" + std::to_string(report.token_usage.prompt_tokens) +
             ", output=" + std::to_string(report.token_usage.output_tokens) +
             ", thought=" + std::to_string(report.token_usage.thought_tokens) +
             cost_buf + ")");
    log.info("Improvements saved:  " +
             std::to_string(report.improvements_found) + " (elapsed " +
             std::to_string(elapsed_s) + "s)");
    if (cfg.auto_apply) {
        log.info("Script rows updated: " +
                 std::to_string(report.script_entries_updated));
        log.info("Cache rows updated:  " +
                 std::to_string(report.cache_entries_updated));
    }
    for (const auto& imp : report.improvements) {
        log.print("  [#" + std::to_string(imp.global_index) + " " +
                  imp.speaker + " | " + imp.category + " (" + imp.severity +
                  ") conf=" + std::to_string(imp.confidence) + "] " +
                  imp.reason);
        log.print("    OLD: " + imp.old_en);
        log.print("    NEW: " + imp.improved_en);
    }
    return kExitSuccess;
}
