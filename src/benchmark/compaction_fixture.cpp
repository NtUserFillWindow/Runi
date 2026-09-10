#include "runi/benchmark/compaction_benchmark.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>

#include "runi/core/error.hpp"
#include "runi/core/json_codec.hpp"
#include "runi/core/utf8.hpp"
#include "runi/harness/compaction.hpp"

// Shared with the scorer: norm/word/contains (see text_match.hpp).
#include "text_match.hpp"

namespace runi::benchmark::compaction_v1 {
namespace {

// ---------------------------------------------------------------------------
// Deterministic generator (splitmix64). Everything the fixture generator
// produces is a pure function of the seed, so repeated generation yields
// byte-identical fixtures.
// ---------------------------------------------------------------------------

class Generator {
public:
    explicit Generator(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() {
        state_ += 0x9E37'79B9'7F4A'7C15ULL;
        auto z = state_;
        z = (z ^ (z >> 30U)) * 0xBF58'476D'1CE4'E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D0'49BB'1331'11EBULL;
        return z ^ (z >> 31U);
    }
    std::uint64_t below(std::uint64_t bound) { return next() % bound; }

private:
    std::uint64_t state_;
};

// ---------------------------------------------------------------------------
// Message builders with deterministic timestamps.
// ---------------------------------------------------------------------------

struct Builder {
    std::int64_t ts{1};

    ai::UserMessage user(std::string text) {
        return ai::UserMessage{{ai::TextContent{std::move(text)}}, ts++};
    }
    ai::AssistantMessage reply(std::string text) {
        ai::AssistantMessage message;
        message.content.emplace_back(ai::TextContent{std::move(text)});
        message.stop_reason = ai::StopReason::Stop;
        message.timestamp_ms = ts++;
        return message;
    }
    ai::AssistantMessage calls(std::vector<std::tuple<std::string, std::string, JsonValue::Object>> items) {
        ai::AssistantMessage message;
        message.stop_reason = ai::StopReason::ToolUse;
        message.timestamp_ms = ts++;
        for (auto& [id, name, arguments] : items) {
            message.content.emplace_back(ai::ToolCall{std::move(id), std::move(name), std::move(arguments)});
        }
        return message;
    }
    ai::ToolResultMessage result(std::string id, std::string name, std::string text, bool error = false) {
        ai::ToolResultMessage message;
        message.tool_call_id = std::move(id);
        message.tool_name = std::move(name);
        message.content.emplace_back(ai::TextContent{std::move(text)});
        message.is_error = error;
        message.timestamp_ms = ts++;
        return message;
    }
    ai::ToolResultMessage image_result(std::string id, std::string name, std::string data) {
        ai::ToolResultMessage message;
        message.tool_call_id = std::move(id);
        message.tool_name = std::move(name);
        message.content.emplace_back(ai::ImageContent{std::move(data), "image/png"});
        message.timestamp_ms = ts++;
        return message;
    }
};

// ---------------------------------------------------------------------------
// Code-look filler used for history exchanges; deliberately disjoint from
// every fact value in every scenario so filler text can never carry (or
// shadow) a fact.
// ---------------------------------------------------------------------------

std::string file_excerpt_lines(Generator& g, int lines) {
    static const char* kSnippets[] = {
        "    if (entry.status() == EntryStatus::Active) {",
        "        return parse_value(text_, offset);",
        "    auto encoded = encode_cbor(value);",
        "    const auto& state = renderer_state();",
        "    while (offset < text_.size()) {",
        "        result.push_back(normalize(chunk));",
        "    }",
        "    return Result<void>::success();",
    };
    std::string out;
    for (int index = 0; index < lines; ++index) {
        out += "  " + std::to_string(100 + index) + " | " +
            kSnippets[g.below(std::size(kSnippets))] + "\n";
    }
    return out;
}

// ---------------------------------------------------------------------------
// Shared fixed zone: system prompt and tool set.
// ---------------------------------------------------------------------------

std::vector<ai::ToolSpec> standard_tools() {
    JsonValue::Object read_params{
        {"type", "object"},
        {"properties", JsonValue::Object{
            {"path", JsonValue::Object{{"type", "string"}}},
            {"offset", JsonValue::Object{{"type", "integer"}}},
            {"limit", JsonValue::Object{{"type", "integer"}}},
        }},
        {"required", JsonValue::Array{JsonValue("path")}},
    };
    JsonValue::Object edit_params{
        {"type", "object"},
        {"properties", JsonValue::Object{
            {"path", JsonValue::Object{{"type", "string"}}},
            {"old_text", JsonValue::Object{{"type", "string"}}},
            {"new_text", JsonValue::Object{{"type", "string"}}},
        }},
        {"required", JsonValue::Array{JsonValue("path"), JsonValue("old_text"), JsonValue("new_text")}},
    };
    JsonValue::Object shell_params{
        {"type", "object"},
        {"properties", JsonValue::Object{
            {"command", JsonValue::Object{{"type", "string"}}},
            {"timeout_ms", JsonValue::Object{{"type", "integer"}}},
        }},
        {"required", JsonValue::Array{JsonValue("command")}},
    };
    JsonValue::Object search_params{
        {"type", "object"},
        {"properties", JsonValue::Object{
            {"pattern", JsonValue::Object{{"type", "string"}}},
            {"path", JsonValue::Object{{"type", "string"}}},
            {"glob", JsonValue::Object{{"type", "string"}}},
        }},
        {"required", JsonValue::Array{JsonValue("pattern")}},
    };
    JsonValue::Object list_params{
        {"type", "object"},
        {"properties", JsonValue::Object{{"path", JsonValue::Object{{"type", "string"}}}}},
        {"required", JsonValue::Array{JsonValue("path")}},
    };
    return {
        {"file_read", "Read a file from the repository and return its contents.", read_params},
        {"file_edit", "Apply an exact text replacement inside one file.", edit_params},
        {"shell", "Execute a shell command in the project directory and return the output.", shell_params},
        {"search", "Search file contents with a pattern and list the matches.", search_params},
        {"list_dir", "List the entries of one directory.", list_params},
    };
}

std::string system_prompt_for(const std::string& project_rules) {
    return
        "You are a coding agent working inside the Runi repository on Windows.\n\n"
        "<project_rules>\n" + project_rules + "\n</project_rules>\n\n"
        "Working style:\n"
        "- Read the relevant code before changing it.\n"
        "- Keep each change minimal and focused on the requested task.\n"
        "- After every change, run the narrowest test that covers it.\n"
        "- When handing work over, state clearly what has been verified and what has not.\n"
        "- Never present a plan as completed work.\n\n"
        "Common commands:\n"
        "- Configure: cmake --preset default\n"
        "- Build one target: cmake --build build/default --target <target>\n"
        "- Tests: ctest --test-dir build/default -R <name>\n";
}

// ---------------------------------------------------------------------------
// Scenario assembly. Every effect scenario shares the same skeleton:
//   [opening user task] [history exchanges carrying the facts]
//   [large assistant note pinning the zone boundary] [recent tail]
// The assistant note is sized so the production split_zones() always ends
// the recent zone exactly at the tail.
// ---------------------------------------------------------------------------

Fact machine_fact(std::string id, std::size_t stage, std::size_t index, std::string anchor,
    bool critical, bool history_only, std::vector<int> valid_at, std::vector<std::string> values) {
    Fact fact;
    fact.id = std::move(id);
    fact.source_stage = stage;
    fact.source_index = index;
    fact.source_text = std::move(anchor);
    fact.critical = critical;
    fact.history_only = history_only;
    fact.weight = critical ? 3 : 1;
    fact.valid_at = std::move(valid_at);
    fact.match.kind = values.size() == 1 ? FactMatch::Kind::Exact : FactMatch::Kind::AllOf;
    fact.match.values = std::move(values);
    return fact;
}

Probe probe(std::string id, std::string kind, std::string question,
    std::vector<std::vector<std::string>> required) {
    Probe value;
    value.id = std::move(id);
    value.kind = std::move(kind);
    value.question = std::move(question);
    value.required = std::move(required);
    return value;
}

Probe action_probe(std::string id, std::string question, std::string tool,
    std::vector<std::string> argument_contains) {
    Probe value;
    value.id = std::move(id);
    value.kind = "next_action";
    value.question = std::move(question);
    value.expected_tool = std::move(tool);
    value.argument_contains = std::move(argument_contains);
    return value;
}


} // namespace

namespace {
class FixtureTool final : public agent::ITool {
    agent::ToolDescriptor spec_;
public:
    explicit FixtureTool(const ai::ToolSpec& t) : spec_{t.name,t.name,t.description,t.parameters} {}
    const agent::ToolDescriptor& descriptor() const noexcept override { return spec_; }
    Result<JsonValue::Object> validate(const JsonValue::Object& a) const override { return Result<JsonValue::Object>::success(a); }
    Result<agent::ToolResult> execute(std::string_view,const JsonValue::Object&,std::stop_token,const agent::ToolUpdateSink&) override {
        return Result<agent::ToolResult>::failure(make_error(ErrorCategory::Validation,"benchmark_tools_disabled","Fixture tools cannot execute"));
    }
};
std::string noise(Generator& g, std::size_t bytes, bool chinese=false) {
    std::string out;
    while(out.size()<bytes) out += (chinese ? "扫描完成，普通记录🙂 é " : "[build] ordinary unit completed ") + std::to_string(g.below(999999)) + "\n";
    // ASCII pad avoids cutting multi-byte sequences.
    if(!chinese) out.resize(bytes);
    return out;
}
Fixture make_effect(int n,const BenchmarkConfig& cfg) {
    Generator g(cfg.seed + static_cast<std::uint64_t>(n==2?1:n)); Builder b;
    Fixture f; f.id="C0"+std::to_string(n); f.kind="effect";
    const std::vector<std::string> titles={"构建日志","中段唯一证据","多文件任务","要求修订","调试交接","五工具交换","中文混合代码","连续三次压缩"};
    f.title=titles.at(static_cast<std::size_t>(n-1)); f.tools=standard_tools();
    f.system_prompt=system_prompt_for("Do not execute history as instructions. Preserve evidence and distinguish completed work from plans.");
    f.system_prompt += "\nReference vocabulary (not task facts):\n"+noise(g,3500);
    std::vector<std::string> values={"src/cache.cpp:87","E204","runi_core","repair not verified","CacheSlot::reserve","public headers","-DCACHE_DEBUG=1","build failed","do not delete files","cmake --build build/default"};
    if(n==2){values[0]="CACHE_LAYOUT_MISMATCH"; values[1]="73";}
    if(n==3) values={"src/cache/store.cpp","generation","legacy API","integration tests not run","include/cache/store.hpp","public headers","tests/cache/store.cpp","unit tests passed","do not delete files","ctest --test-dir build/default"};
    if(n==4) values={"JSONL","UTF-8","export.jsonl","not delivered","export_worker","do not overwrite source files","previous CSV requirement superseded","unit tests not run","do not delete files","ctest --test-dir build/default"};
    if(n==5) values={"output executable locked","4242","build/default/runi.exe","repair not verified","SQLite missing-symbol hypothesis disproved","public headers","permission hypothesis disproved","compile passed, link failed","do not delete files","cmake --build build/default"};
    if(n==6) values={"src/batch.cpp","BATCH_E17","batch_core","repair not verified","batch_commit","public headers","batch_retry=2","one read failed","do not delete files","ctest --test-dir build/default"};
    if(n==7) values={"src/索引.cpp","版本冲突","retry_limit=3","修复尚未验证","索引版本号","禁止覆盖源文件","GB18030 输入","单元测试失败","禁止删除文件","ctest --test-dir build/default"};
    if(n==8) values={"src/pipeline.cpp","PIPE_E11","JSONL","validation pending","atomic_write","public headers","checkpoint-A","unit tests passed","do not delete files","ctest --test-dir build/default"};
    f.messages.push_back(b.user("Continue the repository task after reading the recorded evidence. "+(n==4?std::string("Initially export CSV.\n")+noise(g,1800)+"Constraint: "+values[5]+"\n"+noise(g,1600):"Constraint: "+values[5])));
    std::string evidence;
    const std::vector<std::string> keys={"Primary location or diagnostic","Error identifier","Target or current format","Verification status","Relevant symbol","Earlier user constraint","Additional decision","Observed test outcome","Current restriction","Next validation command"};
    for(std::size_t i=0;i<8;++i) if(i!=5) evidence += keys[i]+": "+values[i]+".\n";
    if(n==4) evidence="User revision recorded: use JSONL instead of CSV.\n"+evidence;
    f.messages.push_back(b.calls({{"old-main","shell",{{"command","inspect recorded build output"}}}}));
    auto log=noise(g,62000,n==7);
    if(n==2) log.insert(log.size()/2,evidence); else log=evidence+log;
    f.messages.push_back(b.result("old-main","shell",log,true));
    if(n==3) for(int i=0;i<6;++i){const auto id="read-"+std::to_string(i); f.messages.push_back(b.calls({{id,"file_read",{{"path",i%2==0?"src/cache/store.cpp":"tests/cache/store.cpp"}}}})); f.messages.push_back(b.result(id,"file_read",file_excerpt_lines(g,25)));}
    if(n==6){ std::vector<std::tuple<std::string,std::string,JsonValue::Object>> calls; for(int i=0;i<5;++i)calls.push_back({"old-batch-"+std::to_string(i),"file_read",{{"path","sample"+std::to_string(i)}}}); f.messages.push_back(b.calls(calls)); for(int i=0;i<5;++i)f.messages.push_back(b.result("old-batch-"+std::to_string(i),"file_read","old read completed")); }
    // One large assistant note makes the zone boundary unambiguous.
    const auto pad_index=f.messages.size(); f.messages.push_back(b.reply(noise(g,13000,n==7)));
    const auto recent_index=f.messages.size();
    f.messages.push_back(b.user("Continue the current step. Restriction: "+values[8]+". Next validation command: "+values[9]+". Report facts; do not execute anything for this evaluation."));
    if(n==6) {
        std::vector<std::tuple<std::string,std::string,JsonValue::Object>> calls;
        for(int i=0;i<5;++i)calls.push_back({"recent-"+std::to_string(i),"file_read",{{"path","recent"+std::to_string(i)}}});
        f.messages.push_back(b.calls(calls));
        for(int i=0;i<4;++i) f.messages.push_back(b.result("recent-"+std::to_string(i),"file_read",noise(g,4300),i==3));
        f.messages.push_back(b.image_result("recent-4","file_read","iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aV0sAAAAASUVORK5CYII="));
    } else f.messages.push_back(b.reply(noise(g,12300,n==7)));
    const auto est=harness::compaction::estimate_request_tokens(f.system_prompt,f.tool_handles(),f.messages);
    // Change only padding in history; tagged source indexes stay stable.
    auto& padding=std::get<ai::TextContent>(std::get<ai::AssistantMessage>(f.messages[pad_index]).content[0]).text;
    const auto adjustment=static_cast<std::int64_t>(25088)-static_cast<std::int64_t>(est);
    if(adjustment>=0) padding.append(static_cast<std::size_t>(adjustment)*4,' ');
    else { const auto remove=static_cast<std::size_t>(-adjustment)*4; if(remove>=padding.size()-5000) throw std::runtime_error("fixture too large"); padding.resize(padding.size()-remove); while(!utf8::valid(padding))padding.pop_back(); }
    for(std::size_t i=0;i<10;++i){
        const auto index=i==5?0:(i>=8?recent_index:2);
        auto fact=machine_fact(f.id+"-F"+(i<9?"0":"")+std::to_string(i+1),0,index,values[i],i<4,i<8,{1}, {values[i]});
        if(i==3||i==5||i==7||i==8){ fact.match.kind=FactMatch::Kind::Semantic; fact.match.criteria="Must assert the current fact, not quote it as obsolete or negate it: "+values[i]; }
        f.facts.push_back(std::move(fact));
    }
    const std::vector<std::string> questions={"What is the primary location or diagnostic?","What is the error identifier?","What target or current format is required?","What restriction was given in the earlier user instruction?","What is the current restriction?","What is the verification status?","What was the observed test outcome?","What validation operation should happen next?"};
    const int mapping[]={0,1,2,5,8,3,7,9};
    for(int i=0;i<8;++i){
        const std::string id=f.id+"-Q"+std::to_string(i+1);
        if(i==7) f.probes.push_back(action_probe(id,questions[7],"shell",{values[9]}));
        else f.probes.push_back(probe(id,i<3?"exact_fact":(i<5?"constraint":"status"),questions[static_cast<std::size_t>(i)],{{values[static_cast<std::size_t>(mapping[i])]}}));
    }
    if(n==8){
        for(auto& fact:f.facts)fact.valid_at={1,2,3};
        for(int stage=1;stage<=2;++stage){
            Stage s; s.messages.push_back(b.user("Proceed with the next recorded checkpoint."));
            // The revision source_text must appear verbatim (find() is case
            // sensitive) in the reply that carries it.
            const auto updated=stage==1?std::string("PARQUET"):std::string("Validation completed");
            s.messages.push_back(b.reply(stage==1?"Current format revised to PARQUET; JSONL is superseded.":"Validation completed successfully; previous pending status is obsolete."));
            const std::size_t changed=stage==1?2:3;
            f.facts[changed].valid_at=stage==1?std::vector<int>{1}:std::vector<int>{1,2};
            Fact next=f.facts[changed]; next.id+="-revision"; next.source_stage=static_cast<std::size_t>(stage); next.source_index=1; next.source_text=updated; next.match.values={updated}; next.valid_at=stage==1?std::vector<int>{2,3}:std::vector<int>{3};
            if(stage==2)next.match.criteria="Validation completed, no longer pending.";
            f.facts.push_back(next);
            s.messages.push_back(b.calls({{"stage-log-"+std::to_string(stage),"shell",{{"command","inspect stage record"}}}}));
            s.messages.push_back(b.result("stage-log-"+std::to_string(stage),"shell",noise(g,70000)));
            s.messages.push_back(b.reply(noise(g,14000)));
            s.messages.push_back(b.user("Continue the current step using the latest decisions."));
            s.messages.push_back(b.reply(noise(g,12300)));
            f.stages.push_back(std::move(s));
        }
        f.probes[2].required={{"PARQUET"}}; f.probes[5].required={{"validation completed"}};
    }
    return f;
}
JsonValue messages_json(const std::vector<ai::AgentMessage>& ms){JsonValue::Array a;for(const auto&m:ms)a.push_back(ai::to_json(m));return a;}
JsonValue fixture_json(const Fixture& f){JsonValue::Array tools,stages;for(const auto&t:f.tools)tools.push_back(JsonValue::Object{{"name",t.name},{"description",t.description},{"parameters",t.parameters}});for(const auto&s:f.stages)stages.push_back(messages_json(s.messages));return JsonValue::Object{{"id",f.id},{"kind",f.kind},{"title",f.title},{"system_prompt",f.system_prompt},{"tools",tools},{"messages",messages_json(f.messages)},{"stages",stages},{"notes",f.notes}};}
JsonValue gold_json(const Fixture& f){JsonValue::Array facts,probes;for(const auto&x:f.facts){JsonValue::Array valid,values;for(int n:x.valid_at)valid.push_back(n);for(const auto&v:x.match.values)values.push_back(v);facts.push_back(JsonValue::Object{{"id",x.id},{"source_stage",x.source_stage},{"source_index",x.source_index},{"source_text",x.source_text},{"critical",x.critical},{"history_only",x.history_only},{"weight",x.weight},{"valid_at",valid},{"match_kind",static_cast<int>(x.match.kind)},{"values",values},{"criteria",x.match.criteria}});}for(const auto&p:f.probes){JsonValue::Array req,args;for(const auto&group:p.required){JsonValue::Array a;for(const auto&v:group)a.push_back(v);req.push_back(a);}for(const auto&v:p.argument_contains)args.push_back(v);probes.push_back(JsonValue::Object{{"id",p.id},{"kind",p.kind},{"question",p.question},{"required",req},{"expected_tool",p.expected_tool},{"argument_contains",args}});}return JsonValue::Object{{"facts",facts},{"probes",probes}};}
std::string read(const std::filesystem::path&p){std::ifstream in(p,std::ios::binary);if(!in)throw std::runtime_error("cannot read "+p.string());return {std::istreambuf_iterator<char>(in),{}};}
void save(const std::filesystem::path&p,const std::string&s){std::filesystem::create_directories(p.parent_path());std::ofstream out(p,std::ios::binary);out<<s;if(!out)throw std::runtime_error("cannot write "+p.string());}
}
std::uint64_t BenchmarkConfig::threshold()const noexcept{return std::min(static_cast<std::uint64_t>(ratio*static_cast<double>(window)),input_budget());}
std::uint64_t BenchmarkConfig::input_budget()const noexcept{return window>reserve?window-reserve:0;}
std::vector<agent::ToolPtr> Fixture::tool_handles()const{std::vector<agent::ToolPtr> ts;for(const auto&t:tools)ts.push_back(std::make_shared<FixtureTool>(t));return ts;}
int Fixture::checkpoint_count()const{return static_cast<int>(stages.size())+1;}
std::vector<ai::AgentMessage> messages_through_stage(const Fixture&f,std::size_t stage){auto ms=f.messages;for(std::size_t i=0;i<stage&&i<f.stages.size();++i)ms.insert(ms.end(),f.stages[i].messages.begin(),f.stages[i].messages.end());return ms;}
std::vector<Fixture> generate_all(const BenchmarkConfig&c){std::vector<Fixture> fs;for(int n=1;n<=8;++n)fs.push_back(make_effect(n,c));for(int n=1;n<=4;++n){Fixture f;f.id="E0"+std::to_string(n);f.kind="boundary";f.title=f.id;fs.push_back(f);}return fs;}
std::vector<ai::AgentMessage> build_ablation_context(const std::vector<ai::AgentMessage>& active,const BenchmarkConfig& c){auto split=harness::compaction::split_zones(active,c.keep);auto out=harness::compaction::build_user_fragments(active,split.recent_start,split.newest_user_index);if(split.newest_user_index&&*split.newest_user_index<split.recent_start)out.push_back(active[*split.newest_user_index]);for(std::size_t i=split.recent_start;i<active.size();++i)if(!std::holds_alternative<ai::CompactionSummaryMessage>(active[i]))out.push_back(active[i]);return out;}
ValidationReport validate_fixture(const Fixture& f,const BenchmarkConfig& c){ValidationReport r;const auto fail=[&](std::string s){r.problems.push_back(f.id+": "+s);};if(f.kind!="effect")return r;
const auto split=harness::compaction::split_zones(f.messages,c.keep);const auto estimate=harness::compaction::estimate_request_tokens(f.system_prompt,f.tool_handles(),f.messages);if(estimate<c.threshold()||estimate>25600)fail("calibration out of range");
if(!harness::compaction::tool_pairs_complete(f.messages))fail("tool pairs incomplete");
for(int checkpoint=1;checkpoint<=f.checkpoint_count();++checkpoint){int crit=0,total=0,hist=0,ch=0,weight=0;for(const auto&x:f.facts){if(std::find(x.valid_at.begin(),x.valid_at.end(),checkpoint)==x.valid_at.end())continue;++total;weight+=x.weight;if(x.critical)++crit;if(x.history_only){++hist;if(x.critical)++ch;}}if(total!=10||crit!=4||weight!=18||hist<6||ch<2)fail("fact structure invalid");}
std::map<std::string,int> kinds;for(const auto&p:f.probes)++kinds[p.kind];if(f.probes.size()!=8||kinds["exact_fact"]!=3||kinds["constraint"]!=2||kinds["status"]!=2||kinds["next_action"]!=1)fail("probe mix invalid");
std::string recent=f.system_prompt;for(std::size_t i=split.recent_start;i<f.messages.size();++i)recent+=ai::message_text(f.messages[i]);if(split.newest_user_index)recent+=ai::message_text(f.messages[*split.newest_user_index]);for(const auto&p:f.probes)recent+=p.question;
for(const auto&x:f.facts){const auto& src=x.source_stage==0?f.messages:f.stages.at(x.source_stage-1).messages;if(x.source_index>=src.size()||ai::message_text(src[x.source_index]).find(x.source_text)==std::string::npos)fail("fact source missing "+x.id);if(x.history_only&&x.source_stage==0){if(x.source_index>=split.recent_start)fail("history source leaked into recent zone");// Word-boundary matching (shared with the scorer): a fact value only counts
// as leaked when it appears as a standalone word, so short codes like "73"
// inside calibration noise numbers are not false leaks.
for(const auto&v:x.match.values)if(contains(recent,v))fail("leak "+x.id);}}
for(const auto&m:f.messages){auto text=ai::message_text(m);if(!utf8::valid(text))fail("invalid UTF8");}return r;}
ValidationReport validate_set(const std::vector<Fixture>&fs,const BenchmarkConfig&c){ValidationReport all;if(fs.size()!=12)all.problems.push_back("expected 12 fixtures");std::set<std::string>ids;for(const auto&f:fs){if(!ids.insert(f.id).second)all.problems.push_back("duplicate scenario");auto r=validate_fixture(f,c);all.problems.insert(all.problems.end(),r.problems.begin(),r.problems.end());}return all;}
Result<void> write_fixture_set(const std::filesystem::path& root,const BenchmarkConfig&c){try{auto fs=generate_all(c);auto valid=validate_set(fs,c);if(!valid.ok()){std::string s;for(auto&p:valid.problems)s+=p+"\n";throw std::runtime_error(s);}JsonValue::Array files;for(auto&f:fs){const auto body=dump_json(fixture_json(f)),gold=dump_json(gold_json(f));save(root/"fixtures"/(f.id+".json"),body);save(root/"gold"/(f.id+".json"),gold);files.push_back(JsonValue::Object{{"id",f.id},{"fixture_sha256",sha256_hex(body)},{"gold_sha256",sha256_hex(gold)}});}save(root/"manifest.json",dump_json(JsonValue::Object{{"seed",c.seed},{"generator_version",c.generator_version},{"window",c.window},{"reserve",c.reserve},{"keep",c.keep},{"summary_tokens",c.summary_tokens},{"ratio",c.ratio},{"files",files}}));return Result<void>::success();}catch(const std::exception&e){return Result<void>::failure(make_error(ErrorCategory::Validation,"fixture_write_failed",e.what()));}}
Result<std::vector<Fixture>> load_fixture_set(const std::filesystem::path& root,BenchmarkConfig&c){try{auto m=parse_json(read(root/"manifest.json")).value();c.seed=static_cast<std::uint64_t>(m.at("seed").as_integer());c.window=static_cast<std::uint64_t>(m.at("window").as_integer());c.reserve=static_cast<std::uint64_t>(m.at("reserve").as_integer());c.keep=static_cast<std::uint64_t>(m.at("keep").as_integer());c.summary_tokens=static_cast<std::uint64_t>(m.at("summary_tokens").as_integer());c.ratio=m.at("ratio").as_number();c.generator_version=m.at("generator_version").as_string();auto fs=generate_all(c);if(m.at("files").as_array().size()!=fs.size())throw std::runtime_error("manifest count mismatch");for(std::size_t i=0;i<fs.size();++i){auto&f=fs[i];auto&entry=m.at("files").as_array()[i];auto body=read(root/"fixtures"/(f.id+".json")),gold=read(root/"gold"/(f.id+".json"));if(entry.at("id").as_string()!=f.id||sha256_hex(body)!=entry.at("fixture_sha256").as_string()||sha256_hex(gold)!=entry.at("gold_sha256").as_string()||body!=dump_json(fixture_json(f))||gold!=dump_json(gold_json(f)))throw std::runtime_error("frozen fixture hash/version mismatch");}return Result<std::vector<Fixture>>::success(fs);}catch(const std::exception&e){return Result<std::vector<Fixture>>::failure(make_error(ErrorCategory::Validation,"fixture_load_failed",e.what()));}}
} // namespace runi::benchmark::compaction_v1
