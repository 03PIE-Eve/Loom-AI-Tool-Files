#include "query_matcher.hpp"
#include <iostream>
#include <stdexcept>

namespace {
using files::query_matching::IgnoreRules;
using files::query_matching::Matcher;
using files::query_matching::PathDecision;
using loom_ai::ports::WorkspaceQueryKind;

void check(bool condition, const char* failure)
{
    if (!condition) throw std::runtime_error(failure);
}

template<class F> void invalid(F fn)
{
    try { fn(); }
    catch (const plugin_runtime::ErrorInfo& error) {
        check(error.code == plugin_runtime::ErrorCode::InvalidArgument && !error.message.empty(), "Invalid input lacked a diagnostic");
        return;
    }
    throw std::runtime_error("Invalid workspace pattern was accepted");
}

void glob()
{
    const Matcher files({WorkspaceQueryKind::Glob, "*.{ts,tsx}", {}});
    check(files.path("src/app.ts", false) == PathDecision::Include, "Glob did not match a nested basename");
    check(files.path("src/ui/panel.tsx", false) == PathDecision::Include, "Glob lost brace alternatives");
    check(files.path("src/app.md", false) == PathDecision::Exclude, "Glob accepted a nonmatching file");
    check(files.path("src/ui", true) == PathDecision::None, "Glob pruned a directory containing possible hits");

    const Matcher recursive({WorkspaceQueryKind::Glob, "src/**/panel.tsx", {}});
    check(recursive.path("src/panel.tsx", false) == PathDecision::Include &&
          recursive.path("src/ui/panel.tsx", false) == PathDecision::Include &&
          recursive.path("other/ui/panel.tsx", false) == PathDecision::Exclude, "Recursive glob lost its anchor");
    const Matcher exclusive({WorkspaceQueryKind::Glob, "!**/older/**", {}});
    check(exclusive.path("data/older/file.txt", false) == PathDecision::Exclude &&
          exclusive.path("data/newer/file.txt", false) == PathDecision::None, "Glob did not preserve a negative rule");
}

void regex()
{
    const Matcher matcher({WorkspaceQueryKind::Regex, "item[0-9]+$", "*.{txt,md}"});
    const auto hit = matcher.firstMatch("é。item12");
    check(hit && hit->start == 5 && hit->end == 11, "Regex range was not a UTF-8 byte range");
    check(!matcher.firstMatch("item12 trailing"), "Regex lost its end anchor");
    check(matcher.path("dir/help.md", false) == PathDecision::Include &&
          matcher.path("dir/secret.ini", false) == PathDecision::Exclude, "Include was not applied as one positive glob");
    const Matcher cursor({WorkspaceQueryKind::Regex, "^", {}});
    auto position = cursor.firstMatch({});
    check(position && position->start == 0 && position->end == 0, "Zero-width regex match was lost");
    invalid([] { Matcher malformed({WorkspaceQueryKind::Regex, "(", {}}); });
    invalid([] { Matcher negative({WorkspaceQueryKind::Regex, "word", "!*.md"}); });
    invalid([] { Matcher list({WorkspaceQueryKind::Regex, "word", "*.md,*.txt"}); });
    const Matcher punctuation({WorkspaceQueryKind::Regex, "word", "file[,-].txt"});
    check(punctuation.path("src/file,.txt", false) == PathDecision::Include, "Include rejected a comma inside a character class");
}

void ignores()
{
    const IgnoreRules root({}, "\xef\xbb\xbf*.tmp\r\n!keep.tmp\r\n");
    check(root.path("doc/cache.tmp", false) == PathDecision::Exclude &&
          root.path("doc/keep.tmp", false) == PathDecision::Include &&
          root.path("doc/keep.md", false) == PathDecision::None, "Ignore matcher lost its three decisions");
    const IgnoreRules level("docs", "/generated.md\n!local.tmp\n");
    check(level.path("docs/generated.md", false) == PathDecision::Exclude &&
          level.path("docs/sub/generated.md", false) == PathDecision::None &&
          level.path("docs/sub/local.tmp", false) == PathDecision::Include, "Ignore matcher lost its directory anchor");
    const IgnoreRules partial({}, "private.txt\ninvalid\\\n!public.tmp\n");
    check(partial.hasInvalidRules() && !root.hasInvalidRules() &&
          partial.path("private.txt", false) == PathDecision::Exclude &&
          partial.path("public.tmp", false) == PathDecision::Include, "Invalid ignore rule discarded valid exclusions or exceptions");
    invalid([] { IgnoreRules oversized({}, QByteArray(65537, 'a')); });
}
} // namespace

int main()
{
    try {
        glob();
        regex();
        ignores();
        return 0;
    } catch (const plugin_runtime::ErrorInfo& error) {
        std::cerr << error.message << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
