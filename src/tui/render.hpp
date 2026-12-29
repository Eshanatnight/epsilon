#pragma once

#include "core/agent.hpp"
#include "core/extensibility.hpp"
#include "core/trust.hpp"
#include "core/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>

struct TranscriptItem {
  std::string role; // "user", "assistant", "tool", "system", "bash", "context"
  std::string title;
  std::string text;
  std::string thinking;
  std::string tool_name;
  std::string tool_arg;
  std::string tool_range;
  bool exclude_from_context = false;
  bool is_error = false;
  bool pending = false;
  std::int64_t start_ms = 0;
  std::int64_t duration_ms = -1;
  std::optional<ContextBreakdown> context_breakdown;
  std::int64_t tokens_before = 0;
};

struct HeaderResources {
  std::size_t skills = 0;
  std::size_t templates = 0;
  std::size_t context_files = 0;
};

struct FooterView {
  std::string cwd;
  std::string git_branch;
  std::string session_name;
  Usage tokens;
  double latest_cache_hit_rate = -1.0;
  std::int64_t estimated_context_tokens = 0;
  std::int64_t context_window = 0;
  bool context_usage_known = true;
  bool auto_compaction = true;
  std::string provider;
  std::string model_id;
  bool model_reasoning = false;
  ThinkingLevel thinking_level = ThinkingLevel::Off;
  std::size_t attached_images = 0;
};

// Theme & formatting helpers
ftxui::Color to_ftxui_color(const Theme& theme, std::string_view token);
std::string thinking_border_token(ThinkingLevel lvl);
std::string format_tokens_compact(std::int64_t count);
std::string format_cwd_tilde(std::string_view cwd);
std::string shorten_path_for_tool(std::string_view raw_path, std::string_view cwd);
std::string spinner_glyph(int frame);

// Pure FTXUI element renderers (functional C++23)
bool supports_epsilon_logo();
ftxui::Element render_epsilon_logo();
ftxui::Element render_epsilon_wordmark();
ftxui::Element render_key_hint(const Theme& theme, std::string_view key, std::string_view desc);
ftxui::Element render_header(const Theme& theme, bool expanded, std::string_view version = "0.1.0",
                             const HeaderResources& resources = {});
std::string language_from_path(std::string_view path);
ftxui::Element render_syntax_line(std::string_view line, std::string_view lang, const Theme& theme);
ftxui::Element render_inline_markdown(std::string_view line, const Theme& theme,
                                      std::string_view base_color_token = "text");
std::string render_latex_text(std::string_view expr);
std::vector<std::string> render_mermaid_ascii(std::string_view src);

struct ThinkingPreview {
  std::string text;
  bool truncated = false;
  std::size_t remaining_lines = 0;
};

ThinkingPreview truncate_thinking_preview(std::string_view thinking, bool expand_thinking, std::size_t max_lines = 5,
                                          std::size_t max_chars = 400);

ftxui::Element render_markdown(std::string_view text, const Theme& theme, std::string_view base_color_token = "text");
ftxui::Element render_user_message(const TranscriptItem& item, const Theme& theme);
ftxui::Element render_skill_message(const TranscriptItem& item, const Theme& theme, bool expand_skills);
ftxui::Element render_compaction_message(const TranscriptItem& item, const Theme& theme, bool expand_compaction);
ftxui::Element render_assistant_message(const TranscriptItem& item, const Theme& theme, bool show_thinking,
                                        bool expand_thinking = false);
ftxui::Element render_tool_execution(const TranscriptItem& item, const Theme& theme, bool expand_tools,
                                     std::int64_t now_ms_val = 0);
ftxui::Element render_bash_execution(const TranscriptItem& item, const Theme& theme, bool expand_tools);
ftxui::Element render_system_message(const TranscriptItem& item, const Theme& theme);
ftxui::Element render_context_usage(const ContextBreakdown& b, const Theme& theme);
ftxui::Element render_transcript_item(const TranscriptItem& item, const Theme& theme, bool show_thinking,
                                      bool expand_tools, std::int64_t now_ms_val = 0);
ftxui::Element render_streaming_block(std::string_view streaming_text, std::string_view streaming_thinking,
                                      const Theme& theme, bool show_thinking, bool expand_thinking = false);
ftxui::Element render_pending_messages(const std::vector<std::string>& steering,
                                       const std::vector<std::string>& follow_up, const Theme& theme);
ftxui::Element render_editor_box(ftxui::Element editor_el, const Theme& theme, ThinkingLevel thinking_level,
                                 bool is_bash_mode, bool is_streaming, int spinner_frame,
                                 std::string_view status_notice, int hidden_lines = 0,
                                 std::string_view toast_notice = "");
struct PickerItem {
  std::string value;
  std::string primary;
  std::string secondary; // e.g. "(Sonnet 4.5)"
  std::string badge;     // e.g. "[anthropic]"
  bool is_current = false;
};

struct PickerView {
  std::string title;
  std::string hint;
  std::string empty_text = "No matching items";
  std::vector<PickerItem> items;
  int selected = 0;
  bool show_search = true;
};

struct SessionTreeRow {
  std::string entry_id;
  std::string role; // "user", "assistant", "tool", "compaction", "system"
  std::string summary;
  std::string label;
  std::string copy_text;
  std::string timestamp;
  int depth = 0;
  bool is_current = false;
};

struct SessionTreeView {
  std::vector<SessionTreeRow> rows;
  int selected = 0;
  std::string filter_mode = "default";
  bool show_label_time = false;
  bool labeling = false;
};

std::vector<SessionTreeRow> build_session_tree_rows(const SessionState& session, const std::string& filter_mode,
                                                    const std::string& cwd);
ftxui::Element render_session_tree(const SessionTreeView& view, ftxui::Element search_el, ftxui::Element label_el,
                                   const Theme& theme);

double compute_latest_cache_hit_rate(const std::vector<AgentMessage>& messages);
float step_prompt_scroll_ratio(const std::vector<TranscriptItem>& items, float current_ratio, int direction);
ftxui::Element render_scrollbar(float scroll_ratio, int total_items, const Theme& theme);
ftxui::Element render_footer(const FooterView& view, const Theme& theme);
ftxui::Element render_inline_autocomplete(const std::vector<PickerItem>& items, int selected,
                                          std::string_view empty_text, const Theme& theme);
ftxui::Element render_selector_panel(const PickerView& view, ftxui::Element search_el, const Theme& theme);
ftxui::Element render_trust_selector(const std::string& cwd,
                                     const std::optional<ProjectTrustStoreEntry>& saved_decision, bool project_trusted,
                                     const std::vector<ProjectTrustOption>& options, int selected, const Theme& theme);
ftxui::Element render_trust_prompt(const std::string& cwd, const std::vector<ProjectTrustOption>& options, int selected,
                                   const Theme& theme);

struct AskQuestionView {
  std::string question;
  std::vector<std::string> options;
  std::vector<std::string> descriptions;
  std::vector<bool> checked;
  int cursor = 0;
  std::size_t index = 0;
  std::size_t total = 1;
  bool multi_select = false;
  bool allow_other = true;
  bool typing_other = false;
};

ftxui::Element render_ask_question_panel(const AskQuestionView& view, ftxui::Element input_el, const Theme& theme);

struct ScreenPoint {
  int x = 0;
  int y = 0;
  bool operator==(const ScreenPoint&) const = default;
};

struct TextSelection {
  bool active = false;
  ScreenPoint start;
  ScreenPoint end;
};

bool is_cell_selected(const TextSelection& sel, int x, int y);
std::string extract_selected_text(const std::vector<std::vector<std::string>>& cells, const TextSelection& sel,
                                  const ftxui::Box& exclude_box = {-1, -1, -1, -1});
ftxui::Element with_text_selection(ftxui::Element child, const TextSelection& sel, const ftxui::Box* exclude_box,
                                   std::vector<std::vector<std::string>>* captured_cells);
