// AC-02 (compression half): injected thresholds, pinned context survives,
// recent entries stay verbatim, a summary replaces the dropped prefix.
#include "test_support.hpp"

using namespace ztest;

int main() {
  CancellationToken token;

  // Custom summarizer: the summary embeds what was dropped; pinned and
  // recent entries stay verbatim.
  {
    auto model = std::make_shared<EchoModel>();
    SessionOptions options;
    options.compression.max_messages = 4;
    options.compression.keep_recent = 2;
    std::size_t summarizer_dropped = 0;
    options.compression.summarizer =
        [&summarizer_dropped](const std::vector<Message>& dropped) {
          summarizer_dropped = dropped.size();
          std::string text = "SUMMARY[";
          for (const auto& m : dropped) {
            text += m.content;
            text += ";";
          }
          text += "]";
          return text;
        };
    auto session = Session::create(
        "z1", options, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    CHECK((*session.value)->submit_prompt("KEY-CONTEXT-42", true).ok());
    CHECK((*session.value)->run_until_idle(token).status ==
          RunStatus::Finished);
    for (const char* prompt : {"m1", "m2", "m3"}) {
      CHECK((*session.value)->submit_prompt(prompt).ok());
      CHECK((*session.value)->run_until_idle(token).status ==
            RunStatus::Finished);
    }

    std::vector<EventKind> kinds;
    CHECK((*session.value)->stats().compressions >= 1);
    CHECK(summarizer_dropped >= 1);
    auto history = (*session.value)->history();
    // Pinned key context survives every compression round.
    CHECK(history_contains(history, Role::User, "KEY-CONTEXT-42"));
    bool pinned_present = false;
    bool summary_present = false;
    for (const auto& m : history) {
      if (m.content.find("KEY-CONTEXT-42") != std::string::npos) {
        pinned_present = true;
        CHECK(m.pinned);
      }
      if (m.summary) {
        summary_present = true;
        CHECK(m.content.rfind("SUMMARY[", 0) == 0);
      }
    }
    CHECK(pinned_present);
    CHECK(summary_present);
    // The oldest non-pinned user prompt was dropped as a raw entry.
    bool raw_m1 = false;
    for (const auto& m : history) {
      if (m.role == Role::User && m.content == "m1") raw_m1 = true;
    }
    CHECK(!raw_m1);
    // The most recent exchange is verbatim.
    CHECK(history_contains(history, Role::User, "m3"));
    CHECK(history_contains(history, Role::Assistant, "echo:m3"));
    // The model still receives the key context after compression.
    CHECK(!model->seen.empty());
    if (!model->seen.empty()) {
      CHECK(history_contains(model->seen.back(), Role::User,
                             "KEY-CONTEXT-42"));
    }
    (void)kinds;
  }

  // Default summarizer names the dropped entries it replaces.
  {
    auto model = std::make_shared<EchoModel>();
    SessionOptions options;
    options.compression.max_messages = 3;
    options.compression.keep_recent = 1;
    auto session = Session::create(
        "z2", options, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    for (const char* prompt : {"first", "second"}) {
      CHECK((*session.value)->submit_prompt(prompt).ok());
      CHECK((*session.value)->run_until_idle(token).status ==
            RunStatus::Finished);
    }
    auto history = (*session.value)->history();
    bool found = false;
    for (const auto& m : history) {
      if (m.summary) {
        found = true;
        CHECK_CONTAINS(m.content, "first");
      }
    }
    CHECK(found);
    CHECK((*session.value)->stats().dropped_messages >= 1);
  }

  // Disabled policy: nothing is dropped.
  {
    auto model = std::make_shared<EchoModel>();
    auto session = Session::create(
        "z3", SessionOptions{}, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    for (const char* prompt : {"d1", "d2", "d3"}) {
      CHECK((*session.value)->submit_prompt(prompt).ok());
      CHECK((*session.value)->run_until_idle(token).status ==
            RunStatus::Finished);
    }
    CHECK((*session.value)->stats().compressions == 0);
    CHECK((*session.value)->history().size() == 6);
  }

  // compress_now forces one round under the same keep-recent rule.
  {
    auto model = std::make_shared<EchoModel>();
    SessionOptions options;
    options.compression.keep_recent = 2;
    auto session = Session::create(
        "z4", options, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    for (const char* prompt : {"f1", "f2"}) {
      CHECK((*session.value)->submit_prompt(prompt).ok());
      CHECK((*session.value)->run_until_idle(token).status ==
            RunStatus::Finished);
    }
    CHECK((*session.value)->history().size() == 4);
    std::size_t dropped = (*session.value)->compress_now();
    CHECK(dropped == 2);
    auto history = (*session.value)->history();
    CHECK(history.size() == 3);
    if (history.size() == 3) {
      CHECK(history[0].summary);
      CHECK(history[1].content == "f2");
      CHECK(history[2].content == "echo:f2");
    }
  }


  // Character-count trigger fires even when the message count is small.
  {
    auto model = std::make_shared<EchoModel>();
    SessionOptions options;
    options.compression.max_chars = 30;
    options.compression.keep_recent = 1;
    auto session = Session::create(
        "z5", options, SessionDeps{model, nullptr, nullptr});
    CHECK(session.ok());
    for (const char* prompt : {"a fairly long first prompt here",
                               "a second long prompt follows"}) {
      CHECK((*session.value)->submit_prompt(prompt).ok());
      CHECK((*session.value)->run_until_idle(token).status ==
            RunStatus::Finished);
    }
    CHECK((*session.value)->stats().compressions >= 1);
    auto history = (*session.value)->history();
    bool summary_present = false;
    for (const auto& m : history) {
      if (m.summary) summary_present = true;
    }
    CHECK(summary_present);
    CHECK(history_contains(history, Role::Assistant, "echo:a second"));
  }

  return ztest::finish("test_compression");
}