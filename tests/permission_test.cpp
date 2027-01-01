#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>

#include "fakes.hpp"
#include "minimal/tools/permission.hpp"

using namespace minimal::tools;
using minimal::testing::AddPatterns;
using minimal::testing::Rules;

namespace {

PatternSubjects Stages(std::string whole, std::vector<std::string> stages) {
    PatternSubjects s;
    s.whole = std::move(whole);
    s.stages = std::move(stages);
    return s;
}

PatternSubjects Path(std::string path) {
    PatternSubjects s;
    s.whole = std::move(path);
    return s;
}

}  // namespace

TEST_CASE("most_restrictive is the lattice meet", "[permission]") {
    CHECK(most_restrictive(PermissionMode::AlwaysAllow, PermissionMode::Ask) == PermissionMode::Ask);
    CHECK(most_restrictive(PermissionMode::Ask, PermissionMode::AlwaysDeny) == PermissionMode::AlwaysDeny);
    CHECK(most_restrictive(PermissionMode::AlwaysDeny, PermissionMode::AlwaysAllow) == PermissionMode::AlwaysDeny);

    SECTION("commutative and idempotent") {
        for (auto a : {PermissionMode::AlwaysDeny, PermissionMode::Ask, PermissionMode::AlwaysAllow}) {
            CHECK(most_restrictive(a, a) == a);
            for (auto b : {PermissionMode::AlwaysDeny, PermissionMode::Ask, PermissionMode::AlwaysAllow}) {
                CHECK(most_restrictive(a, b) == most_restrictive(b, a));
            }
        }
    }
}

TEST_CASE("apply_run_mode", "[permission]") {
    SECTION("Bypass turns Ask into Allow but never overrides a Deny") {
        CHECK(apply_run_mode(PermissionMode::Ask, PermissionRunMode::Bypass) == PermissionMode::AlwaysAllow);
        CHECK(apply_run_mode(PermissionMode::AlwaysAllow, PermissionRunMode::Bypass) == PermissionMode::AlwaysAllow);
        CHECK(apply_run_mode(PermissionMode::AlwaysDeny, PermissionRunMode::Bypass) == PermissionMode::AlwaysDeny);
    }
    SECTION("AllowOnly turns Ask into Deny so headless runs never block") {
        CHECK(apply_run_mode(PermissionMode::Ask, PermissionRunMode::AllowOnly) == PermissionMode::AlwaysDeny);
        CHECK(apply_run_mode(PermissionMode::AlwaysAllow, PermissionRunMode::AllowOnly) == PermissionMode::AlwaysAllow);
        CHECK(apply_run_mode(PermissionMode::AlwaysDeny, PermissionRunMode::AllowOnly) == PermissionMode::AlwaysDeny);
    }
    SECTION("Normal is identity") {
        for (auto m : {PermissionMode::AlwaysDeny, PermissionMode::Ask, PermissionMode::AlwaysAllow}) {
            CHECK(apply_run_mode(m, PermissionRunMode::Normal) == m);
        }
    }
}

TEST_CASE("a subagent can never escalate past its parent", "[permission][subagent]") {
    CHECK(clamp_run_mode(PermissionRunMode::Normal, PermissionRunMode::Bypass) == PermissionRunMode::Normal);
    CHECK(clamp_run_mode(PermissionRunMode::Normal, PermissionRunMode::AllowOnly) == PermissionRunMode::AllowOnly);
    CHECK(clamp_run_mode(PermissionRunMode::AllowOnly, PermissionRunMode::Bypass) == PermissionRunMode::AllowOnly);
}

TEST_CASE("a tool with no rule asks", "[permission]") {
    // The fail-safe default: nobody's spec governs the tool (an unclaimed
    // plugin tool, or a test policy that never named it), so a human decides.
    const PermissionPolicy empty;
    PermissionReason why;
    CHECK(empty.mode_for("anything", {}, false, &why) == PermissionMode::Ask);
    CHECK(why.text == "no permission rule for anything");
    CHECK(empty.outside_mode_for("anything", std::filesystem::path("/etc/passwd")) ==
          PermissionMode::Ask);
    CHECK_FALSE(empty.has_patterns("anything"));
    CHECK_FALSE(empty.ask_pattern_matches("anything", Stages("x", {"x"}), false));
}

TEST_CASE("each tool resolves from its own rule", "[permission]") {
    const auto policy = Rules({{"read", PermissionMode::AlwaysAllow},
                               {"bash", PermissionMode::AlwaysDeny}});
    PermissionReason why;
    CHECK(policy.mode_for("read", {}, false, &why) == PermissionMode::AlwaysAllow);
    CHECK(why.text == "test: read=allow");
    CHECK(policy.mode_for("bash", {}, false) == PermissionMode::AlwaysDeny);
    CHECK(policy.mode_for("write", {}, false) == PermissionMode::Ask);
}

TEST_CASE("a rule without patterns ignores the subject", "[permission][patterns]") {
    // has_patterns() is what lets the executor skip computing a subject; a
    // subject handed in anyway must not change a pattern-free answer.
    const auto policy = Rules({{"read", PermissionMode::AlwaysAllow}});
    CHECK_FALSE(policy.has_patterns("read"));
    CHECK(policy.mode_for("read", Path("/proj/main.cpp"), true) == PermissionMode::AlwaysAllow);
}

TEST_CASE("a matching deny pattern beats the tool's allow default",
          "[permission][patterns][invariant]") {
    // The dotenv shape (tools-fs's spec): read defaults to allow, but a
    // matching deny pattern replaces that mode for the matching path only.
    auto policy = Rules({{"read", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "read",
                {{"**/.env", PermissionMode::AlwaysDeny}, {"**/.env.*", PermissionMode::AlwaysDeny}});
    REQUIRE(policy.has_patterns("read"));

    PermissionReason why;
    CHECK(policy.mode_for("read", Path("/proj/.env"), true, &why) == PermissionMode::AlwaysDeny);
    CHECK(why.text == "pattern `**/.env`=deny");
    CHECK(policy.mode_for("read", Path("/proj/sub/.env.local"), true) == PermissionMode::AlwaysDeny);
    // A non-matching path keeps the tool's default.
    CHECK(policy.mode_for("read", Path("/proj/main.cpp"), true, &why) ==
          PermissionMode::AlwaysAllow);
    CHECK(why.text == "test: read=allow");
    // No subject (the tool named no path): only the default applies.
    CHECK(policy.mode_for("read", {}, true) == PermissionMode::AlwaysAllow);
}

TEST_CASE("a path deny or ask matches whatever the case; an allow matches as written",
          "[permission][patterns][invariant]") {
    // Regression: on a case-insensitive filesystem `.ENV` opens `.env`, and
    // confinement keeps the case the call typed, so a byte-exact `**/.env`
    // deny let the secrets be read and written.
    auto policy = Rules({{"read", PermissionMode::AlwaysAllow}, {"write", PermissionMode::AlwaysDeny}});
    AddPatterns(policy, "read",
                {{"**/.env", PermissionMode::AlwaysDeny}, {"**/.env.*", PermissionMode::AlwaysDeny},
                 {"**/Secrets/**", PermissionMode::Ask}});
    AddPatterns(policy, "write", {{"**/.minimal/plans/**", PermissionMode::AlwaysAllow}});
    for (const char* dotenv : {"/proj/.ENV", "/proj/.Env", "/proj/sub/.ENV.local"}) {
        INFO(dotenv);
        CHECK(policy.mode_for("read", Path(dotenv), true) == PermissionMode::AlwaysDeny);
    }
    CHECK(policy.mode_for("read", Path("/proj/secrets/k"), true) == PermissionMode::Ask);
    CHECK(policy.ask_pattern_matches("read", Path("/proj/SECRETS/k"), true));
    // Folding only ever restricts: an allow does not widen to another case.
    CHECK(policy.mode_for("write", Path("/proj/.minimal/plans/p.md"), true) ==
          PermissionMode::AlwaysAllow);
    CHECK(policy.mode_for("write", Path("/proj/.MINIMAL/plans/p.md"), true) ==
          PermissionMode::AlwaysDeny);
    // Under a deny default a folded ask would widen the answer to a prompt
    // bypass approves: there an ask matches as written.
    auto strict = Rules({{"read", PermissionMode::AlwaysDeny}});
    AddPatterns(strict, "read", {{"**/secrets/**", PermissionMode::Ask}});
    CHECK(strict.mode_for("read", Path("/proj/secrets/k"), true) == PermissionMode::Ask);
    CHECK(strict.mode_for("read", Path("/proj/SECRETS/k"), true) == PermissionMode::AlwaysDeny);
    // A command line is not a path: its rules match as written.
    auto bash = Rules({{"bash", PermissionMode::AlwaysAllow}});
    AddPatterns(bash, "bash", {{"rm *", PermissionMode::AlwaysDeny}});
    CHECK(bash.mode_for("bash", Path("RM x"), false) == PermissionMode::AlwaysAllow);
}

TEST_CASE("a path glob `dir/**` covers the directory itself", "[permission][patterns]") {
    // Regression: `/tmp/**` needed the slash after `tmp`, so `ls /tmp` fell
    // to the default its allow was written to lift.
    auto policy = Rules({{"read", PermissionMode::AlwaysDeny}});
    AddPatterns(policy, "read", {{"/tmp/**", PermissionMode::AlwaysAllow}});
    CHECK(policy.mode_for("read", Path("/tmp"), true) == PermissionMode::AlwaysAllow);
    CHECK(policy.mode_for("read", Path("/tmp/x/y"), true) == PermissionMode::AlwaysAllow);
    CHECK(policy.mode_for("read", Path("/tmpx"), true) == PermissionMode::AlwaysDeny);
    // Matching the directory itself, `x/**` is as specific as `x`: an ask
    // on the directory is not outranked by the slash it never matched.
    auto ask = Rules({{"read", PermissionMode::AlwaysAllow}});
    AddPatterns(ask, "read", {{"**/secrets/**", PermissionMode::AlwaysAllow},
                              {"**/secrets", PermissionMode::Ask}});
    CHECK(ask.mode_for("read", Path("/p/secrets"), true) == PermissionMode::Ask);
    CHECK(ask.mode_for("read", Path("/p/secrets/k"), true) == PermissionMode::AlwaysAllow);
    // And a deny `dir/**` covers the directory as it does what is under it.
    auto deny = Rules({{"read", PermissionMode::AlwaysAllow}});
    AddPatterns(deny, "read", {{"**/.git/**", PermissionMode::AlwaysDeny}});
    CHECK(deny.mode_for("read", Path("/p/.git"), true) == PermissionMode::AlwaysDeny);
    CHECK(deny.mode_for("read", Path("/p/.GIT"), true) == PermissionMode::AlwaysDeny);
    // A command line is not a path: `/**` there is as written.
    auto bash = Rules({{"bash", PermissionMode::AlwaysAllow}});
    AddPatterns(bash, "bash", {{"ls /tmp/**", PermissionMode::AlwaysDeny}});
    CHECK(bash.mode_for("bash", Path("ls /tmp"), false) == PermissionMode::AlwaysAllow);
}

TEST_CASE("a matching pattern replaces the default, in either direction",
          "[permission][patterns]") {
    // `default: deny` + `allow: ["git *"]` carves out exactly what the allow
    // names; an ask pattern under a deny default asks for what it names. The
    // default is the answer only when NO pattern wins.
    auto policy = Rules({{"bash", PermissionMode::AlwaysDeny}});
    AddPatterns(policy, "bash",
                {{"git *", PermissionMode::AlwaysAllow}, {"make *", PermissionMode::Ask}});

    CHECK(policy.mode_for("bash", Stages("git status", {"git status"}), false) ==
          PermissionMode::AlwaysAllow);
    CHECK(policy.mode_for("bash", Stages("make install", {"make install"}), false) ==
          PermissionMode::Ask);
    CHECK(policy.mode_for("bash", Stages("rm -rf x", {"rm -rf x"}), false) ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("allow_eligible=false keeps allow rules inert but ask/deny rules live",
          "[permission][patterns]") {
    auto policy = Rules({{"bash", PermissionMode::AlwaysDeny}});
    AddPatterns(policy, "bash",
                {{"git status", PermissionMode::AlwaysAllow},
                 {"git status *", PermissionMode::AlwaysAllow},
                 {"git *--output*", PermissionMode::AlwaysDeny},
                 {"git log", PermissionMode::Ask}});

    PatternSubjects eligible = Stages("git status", {"git status"});
    CHECK(policy.mode_for("bash", eligible, false) == PermissionMode::AlwaysAllow);

    // Same stages, but the tool vouches for nothing (e.g. `git status > f`):
    // the allow rule no longer applies and the rule's default stands.
    PatternSubjects ineligible = eligible;
    ineligible.allow_eligible = false;
    CHECK(policy.mode_for("bash", ineligible, false) == PermissionMode::AlwaysDeny);

    // No stages at all + ineligible: the whole-line fallback must not let an
    // allow through either.
    PatternSubjects whole_only;
    whole_only.whole = "git status --short";
    whole_only.allow_eligible = false;
    CHECK(policy.mode_for("bash", whole_only, false) == PermissionMode::AlwaysDeny);

    // ask/deny rules still apply when ineligible.
    PatternSubjects asked = Stages("git log", {"git log"});
    asked.allow_eligible = false;
    CHECK(policy.mode_for("bash", asked, false) == PermissionMode::Ask);
}

TEST_CASE("staged subjects: allow needs every stage, one ask or deny decides",
          "[permission][patterns]") {
    auto policy = Rules({{"bash", PermissionMode::Ask}});
    AddPatterns(policy, "bash",
                {{"git status", PermissionMode::AlwaysAllow},
                 {"wc *", PermissionMode::AlwaysAllow},
                 {"git push *", PermissionMode::AlwaysDeny},
                 {"* | sh", PermissionMode::AlwaysDeny}});

    PermissionReason why;
    CHECK(policy.mode_for("bash", Stages("git status | wc -l", {"git status", "wc -l"}), false,
                          &why) == PermissionMode::AlwaysAllow);
    CHECK(why.text == "every command matches an allow pattern");
    // One stage no allow covers: the default -- and the reason names it, so
    // the model is not left guessing which part kept the command out.
    CHECK(policy.mode_for("bash", Stages("git status; ls", {"git status", "ls"}), false, &why) ==
          PermissionMode::Ask);
    CHECK(why.text == "test: bash=ask; no allow pattern matches `ls`");
    // The model's words keep the why, not where the rule is written.
    CHECK(why.model == "a rule asks the user about `bash`; no allow pattern matches `ls`");
    // An input the tool cannot vouch for says so instead.
    PatternSubjects redirected = Stages("git status > out", {"git status"});
    redirected.allow_eligible = false;
    CHECK(policy.mode_for("bash", redirected, false, &why) == PermissionMode::Ask);
    CHECK(why.text.rfind("test: bash=ask; allow patterns cannot vouch", 0) == 0);
    // One denied stage denies the whole line.
    CHECK(policy.mode_for("bash", Stages("git status; git push -f", {"git status", "git push -f"}),
                          false) == PermissionMode::AlwaysDeny);
    // The whole line of a compound command still meets ask/deny rules written
    // against it, though every stage alone is allowed.
    CHECK(policy.mode_for("bash", Stages("git status | sh", {"git status", "sh"}), false) ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("a single-stage command's whole line still meets ask/deny rules",
          "[permission][patterns][regression]") {
    // The stage drops a leading reserved word (`time ls /` stages as
    // `ls /`), so a rule written against it can only match the whole line --
    // which was judged only for compound commands, letting the allowed stage
    // win.
    auto policy = Rules({{"bash", PermissionMode::Ask}});
    AddPatterns(policy, "bash",
                {{"ls *", PermissionMode::AlwaysAllow},
                 {"coproc *", PermissionMode::AlwaysDeny},
                 {"time *", PermissionMode::Ask}});

    PermissionReason why;
    CHECK(policy.mode_for("bash", Stages("coproc ls /", {"ls /"}), false, &why) ==
          PermissionMode::AlwaysDeny);
    CHECK(why.text == "pattern `coproc *`=deny");
    CHECK(policy.mode_for("bash", Stages("time ls /", {"ls /"}), false) == PermissionMode::Ask);
    // A line identical to its one stage is unaffected.
    CHECK(policy.mode_for("bash", Stages("ls /", {"ls /"}), false, &why) ==
          PermissionMode::AlwaysAllow);
    CHECK(why.text == "pattern `ls *`=allow");
}

TEST_CASE("specific precedence: a narrower allow carves out of a broad ask",
          "[permission][patterns][specific]") {
    auto policy = Rules({{"bash", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "bash",
                {{"git *", PermissionMode::Ask},
                 {"git status", PermissionMode::AlwaysAllow},
                 {"git status --porcelain*", PermissionMode::AlwaysDeny}});

    PermissionReason why;
    CHECK(policy.mode_for("bash", Stages("git status", {"git status"}), false, &why) ==
          PermissionMode::AlwaysAllow);
    CHECK(why.text == "pattern `git status`=allow");
    CHECK(policy.mode_for("bash", Stages("git push", {"git push"}), false, &why) ==
          PermissionMode::Ask);
    CHECK(why.text == "pattern `git *`=ask");
    // A deny wins whatever its specificity.
    CHECK(policy.mode_for("bash",
                          Stages("git status --porcelain", {"git status --porcelain"}),
                          false) == PermissionMode::AlwaysDeny);
    // Compound: every stage must be allowed; one asking stage asks.
    CHECK(policy.mode_for("bash", Stages("git status; git push", {"git status", "git push"}),
                          false) == PermissionMode::Ask);
}

TEST_CASE("an allow that cannot vouch never outranks a matching ask",
          "[permission][patterns][specific][regression]") {
    // A more specific allow won the subject, so the ask never counted and the
    // call fell to the rule's allow default: adding an inert allow widened
    // what the same rules without it asked about.
    auto policy = Rules({{"bash", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "bash",
                {{"git *", PermissionMode::Ask},
                 {"git status", PermissionMode::AlwaysAllow},
                 {"git log *", PermissionMode::AlwaysAllow},
                 {"* | sh", PermissionMode::Ask}});

    // The input the allow cannot vouch for (`git status > out`).
    PatternSubjects redirected = Stages("git status > out", {"git status"});
    redirected.allow_eligible = false;
    PermissionReason why;
    CHECK(policy.mode_for("bash", redirected, false, &why) == PermissionMode::Ask);
    CHECK(why.text == "pattern `git *`=ask");
    // A respelling an allow never matches (`/usr/bin/git status`).
    auto respelled = Stages("/usr/bin/git status", {"/usr/bin/git status"});
    respelled.restrict_only = {"git status"};
    CHECK(policy.mode_for("bash", respelled, false) == PermissionMode::Ask);
    // The whole line of a compound command, which no allow vouches for.
    CHECK(policy.mode_for("bash", Stages("git log x | sh", {"git log x", "sh"}), false, &why) ==
          PermissionMode::Ask);
    CHECK(why.text == "pattern `* | sh`=ask");
    // Where the allow can vouch, the narrower allow still carves out.
    CHECK(policy.mode_for("bash", Stages("git status", {"git status"}), false) ==
          PermissionMode::AlwaysAllow);
}

TEST_CASE("a broad deny beats a narrower allow", "[permission][patterns][specific]") {
    // Specificity only arbitrates between non-deny rules: an operator's
    // `deny: ["rm *"]` cannot be carved out by an allow, however specific.
    auto policy = Rules({{"bash", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "bash",
                {{"rm *", PermissionMode::AlwaysDeny}, {"rm -i x", PermissionMode::AlwaysAllow}});
    CHECK(policy.mode_for("bash", Stages("rm -i x", {"rm -i x"}), false) ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("specific precedence: equally specific rules go to the stricter",
          "[permission][patterns][specific]") {
    auto policy = Rules({{"bash", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "bash",
                {{"git ?ull", PermissionMode::AlwaysAllow}, {"git p?ll", PermissionMode::Ask}});
    CHECK(policy.mode_for("bash", Stages("git pull", {"git pull"}), false) == PermissionMode::Ask);
}

TEST_CASE("specific precedence: respellings still only tighten",
          "[permission][patterns][specific]") {
    auto policy = Rules({{"bash", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "bash",
                {{"rm *", PermissionMode::AlwaysDeny},
                 {"/bin/rm -i *", PermissionMode::AlwaysAllow}});
    auto subjects = Stages("/bin/rm -i x", {"/bin/rm -i x"});
    subjects.restrict_only = {"rm -i x"};
    CHECK(policy.mode_for("bash", subjects, false) == PermissionMode::AlwaysDeny);

    // An allow rule never matches a restrict-only spelling: it could only widen.
    auto allow_only = Rules({{"bash", PermissionMode::Ask}});
    AddPatterns(allow_only, "bash", {{"rm -i *", PermissionMode::AlwaysAllow}});
    auto respelled = Stages("/bin/rm -i x", {"/bin/rm -i x"});
    respelled.restrict_only = {"rm -i x"};
    CHECK(allow_only.mode_for("bash", respelled, false) == PermissionMode::Ask);
}

TEST_CASE("ask_pattern_matches sees the whole line, stages and respellings",
          "[permission][patterns]") {
    // What blocks a session grant: an operator's ask names THIS invocation.
    auto policy = Rules({{"bash", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "bash",
                {{"git push *", PermissionMode::Ask}, {"rm *", PermissionMode::AlwaysDeny}});

    CHECK(policy.ask_pattern_matches("bash", Stages("git push -f", {"git push -f"}), false));
    CHECK(policy.ask_pattern_matches("bash",
                                     Stages("git status; git push x", {"git status", "git push x"}),
                                     false));
    auto respelled = Stages("/usr/bin/git push x", {"/usr/bin/git push x"});
    respelled.restrict_only = {"git push x"};
    CHECK(policy.ask_pattern_matches("bash", respelled, false));
    // Deny patterns are not ask patterns; non-matching subjects match nothing.
    CHECK_FALSE(policy.ask_pattern_matches("bash", Stages("rm x", {"rm x"}), false));
    CHECK_FALSE(policy.ask_pattern_matches("bash", Stages("git status", {"git status"}), false));
    CHECK_FALSE(policy.ask_pattern_matches("other", Stages("git push x", {"git push x"}), false));
}

TEST_CASE("the outside-the-project rule", "[permission][out_of_workdir]") {
    auto policy = Rules({{"write", PermissionMode::AlwaysAllow}}, PermissionMode::AlwaysDeny);
    policy.tools["write"].outside->patterns.push_back({"/tmp/**", PermissionMode::AlwaysAllow});

    PermissionReason why;
    CHECK(policy.outside_mode_for("write", std::filesystem::path("/etc/passwd"), &why) ==
          PermissionMode::AlwaysDeny);
    // The reason names the path no allow pattern let out.
    CHECK(why.text ==
          "test: write outside the project=deny; no allow pattern matches `/etc/passwd`");
    CHECK(why.model ==
          "a rule denies `write` outside the project; no allow pattern matches `/etc/passwd`");
    // Its patterns match the canonical absolute path.
    CHECK(policy.outside_mode_for("write", std::filesystem::path("/tmp/scratch/a.txt")) ==
          PermissionMode::AlwaysAllow);
    // An unresolvable path matches no pattern: only the rule's mode applies.
    CHECK(policy.outside_mode_for("write", std::nullopt) == PermissionMode::AlwaysDeny);

    SECTION("a tool without an outside rule asks") {
        policy.tools["write"].outside.reset();
        CHECK(policy.outside_mode_for("write", std::filesystem::path("/etc/passwd"), &why) ==
              PermissionMode::Ask);
        CHECK(why.text == "no outside-the-project rule for write");
    }
}

TEST_CASE("under a read root the outside ask patterns match as outside_mode_for matched them",
          "[permission][out_of_workdir][invariant]") {
    // Regression: a read root lifts a deny outside rule to allow, so its ask
    // patterns match case-folded there -- but the ask-pattern list folded by
    // the written deny, found none, and the Ask had no pattern behind it: a
    // session grant satisfied it without a prompt.
    auto policy = Rules({{"read", PermissionMode::AlwaysAllow}}, PermissionMode::AlwaysDeny);
    policy.tools["read"].outside->patterns.push_back({"/data/**", PermissionMode::Ask});
    const std::filesystem::path shouted("/DATA/k");
    CHECK(policy.outside_mode_for("read", shouted, nullptr, /*in_read_root=*/true) ==
          PermissionMode::Ask);
    CHECK(policy.outside_ask_pattern_matches("read", shouted, /*in_read_root=*/true));
    CHECK(policy.outside_ask_patterns_matching("read", shouted, /*in_read_root=*/true) ==
          std::vector<std::string>{"/data/**"});
    // Outside a read root the deny stands, and the ask matches as written.
    CHECK(policy.outside_mode_for("read", shouted) == PermissionMode::AlwaysDeny);
    CHECK_FALSE(policy.outside_ask_pattern_matches("read", shouted));
}

TEST_CASE("operator_only folds most-restrictively over an untrusted preset's rules",
          "[permission][untrusted]") {
    // A project-local preset said `bash: allow` and `read: deny`; the
    // operator's rules alone say bash asks and read is allowed. The preset
    // may narrow (read denied) but never widen (bash still asks).
    auto policy = Rules({{"bash", PermissionMode::AlwaysAllow}, {"read", PermissionMode::AlwaysDeny}},
                        PermissionMode::AlwaysAllow);
    auto floor = Rules({{"bash", PermissionMode::Ask}, {"read", PermissionMode::AlwaysAllow}},
                       PermissionMode::Ask);
    AddPatterns(floor, "bash", {{"git push *", PermissionMode::Ask}});
    policy.operator_only = std::make_shared<const PermissionPolicy>(std::move(floor));

    PermissionReason why;
    CHECK(policy.mode_for("bash", Stages("ls", {"ls"}), false, &why) == PermissionMode::Ask);
    CHECK(why.text.starts_with("project preset may only narrow: "));
    CHECK(policy.mode_for("read", {}, true) == PermissionMode::AlwaysDeny);
    // The fold covers the outside-the-project rule too.
    CHECK(policy.outside_mode_for("read", std::filesystem::path("/etc/hosts")) ==
          PermissionMode::Ask);
    // The operator's patterns count: has_patterns and the ask-pattern grant
    // block see them though the preset's own rule carries none.
    CHECK(policy.has_patterns("bash"));
    CHECK(policy.ask_pattern_matches("bash", Stages("git push x", {"git push x"}), false));
}


TEST_CASE("mode_for names the stages no allow pattern won", "[permission][ask_cause]") {
    PermissionPolicy policy;
    AddPatterns(policy, "bash",
                {{"git *", PermissionMode::AlwaysAllow}, {"git push *", PermissionMode::Ask}},
                PermissionMode::Ask);

    SECTION("a stage no pattern matches") {
        PermissionReason why;
        CHECK(policy.mode_for("bash", Stages("git status && make", {"git status", "make"}),
                              false, &why) == PermissionMode::Ask);
        CHECK(why.unallowed_stages == std::vector<std::string>{"make"});
    }
    SECTION("a stage an ask pattern won") {
        PermissionReason why;
        CHECK(policy.mode_for("bash", Stages("git push origin", {"git push origin"}), false,
                              &why) == PermissionMode::Ask);
        CHECK(why.unallowed_stages == std::vector<std::string>{"git push origin"});
    }
    SECTION("every stage allowed names none") {
        PermissionReason why;
        CHECK(policy.mode_for("bash", Stages("git status | git log", {"git status", "git log"}),
                              false, &why) == PermissionMode::AlwaysAllow);
        CHECK(why.unallowed_stages.empty());
    }
    SECTION("a decomposition no allow may vouch for leaves every stage unallowed") {
        PatternSubjects subjects = Stages("git status > out", {"git status"});
        subjects.allow_eligible = false;
        PermissionReason why;
        CHECK(policy.mode_for("bash", subjects, false, &why) == PermissionMode::Ask);
        CHECK(why.unallowed_stages == std::vector<std::string>{"git status"});
    }
    SECTION("an unstaged subject names none") {
        PermissionReason why;
        CHECK(policy.mode_for("bash", Path("make"), false, &why) == PermissionMode::Ask);
        CHECK(why.unallowed_stages.empty());
    }
}

TEST_CASE("a project preset's narrowing names the floor's unallowed stages",
          "[permission][ask_cause]") {
    PermissionPolicy floor;
    AddPatterns(floor, "bash", {{"git status", PermissionMode::AlwaysAllow}}, PermissionMode::Ask);
    PermissionPolicy policy;
    AddPatterns(policy, "bash", {{"git *", PermissionMode::AlwaysAllow}}, PermissionMode::Ask);
    policy.operator_only = std::make_shared<const PermissionPolicy>(std::move(floor));

    PermissionReason why;
    CHECK(policy.mode_for("bash", Stages("git log", {"git log"}), false, &why) ==
          PermissionMode::Ask);
    CHECK(why.unallowed_stages == std::vector<std::string>{"git log"});
}

TEST_CASE("a call allowed by its rule's default names no unallowed stage",
          "[permission][ask_cause]") {
    PermissionPolicy policy;
    AddPatterns(policy, "bash", {{"git *", PermissionMode::AlwaysAllow}},
                PermissionMode::AlwaysAllow);

    PermissionReason why;
    CHECK(policy.mode_for("bash", Stages("git status && make", {"git status", "make"}), false,
                          &why) == PermissionMode::AlwaysAllow);
    CHECK(why.unallowed_stages.empty());
}
