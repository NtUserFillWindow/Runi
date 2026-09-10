#include "runi/benchmark/compaction_benchmark.hpp"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <sstream>
#include "runi/core/json_codec.hpp"
#include "runi/harness/agent_session.hpp"
#include "runi/harness/compaction.hpp"
namespace runi::benchmark::compaction_v1 {
namespace {
void save(const std::filesystem::path&p,const std::string&s){std::filesystem::create_directories(p.parent_path());std::ofstream f(p,std::ios::binary);f<<s;if(!f)throw std::runtime_error("cannot write artifact");}
JsonValue ms_json(const std::vector<ai::AgentMessage>&ms){JsonValue::Array a;for(auto&m:ms)a.push_back(ai::to_json(m));return a;}
JsonValue request(const ai::ModelDescriptor&m,const ai::Context&c){return m.api=="anthropic-messages"?ai::anthropic_messages_request(m,c,{}):ai::openai_chat_request(m,c,{});}
std::size_t bytes(JsonValue r){auto&o=r.as_object();for(auto it=o.begin();it!=o.end();)if(it->first!="system"&&it->first!="messages"&&it->first!="tools")it=o.erase(it);else++it;return dump_json(r).size();}
ai::Context context(const Fixture&f,const std::vector<ai::AgentMessage>&ms){ai::Context c;c.system_prompt=f.system_prompt;c.tools=f.tools;c.messages=ai::default_convert_to_llm(ms);return c;}
JsonValue fact_json(const FactScores&s){JsonValue::Array a;for(auto&f:s.facts){JsonValue::Array sources,evidence;for(auto&v:f.sources)sources.push_back(v);for(auto&v:f.evidence)evidence.push_back(v);a.push_back(JsonValue::Object{{"id",f.id},{"verdict",f.verdict},{"anchor_found",f.anchor_found},{"weight",f.weight},{"critical",f.critical},{"history_only",f.history_only},{"sources",sources},{"evidence",evidence}});}return JsonValue::Object{{"facts",a},{"pending_weight",s.pending_weight},{"machine_weight",s.machine_weight},{"note","Machine exact-match subset only; final FR/KFR/HFR need semantic review and conflict checks."}};}
JsonValue probes_json(const ContinuationScores&s){JsonValue::Array a;for(auto&p:s.probes)a.push_back(JsonValue::Object{{"id",p.id},{"passed",p.passed},{"reason",p.reason},{"answer",p.answer}});return JsonValue::Object{{"status",s.status},{"cp_automatic",s.cp()},{"probes",a}};}
JsonValue usage_json(const ai::Usage&u){return JsonValue::Object{{"input",u.input},{"output",u.output},{"cache_read",u.cache_read},{"cache_write",u.cache_write},{"total_tokens",u.total_tokens}};}
}
HttpTokenCounter::HttpTokenCounter(std::string base,std::string key,std::string model):api_key_(std::move(key)),model_id_(std::move(model)){while(base.ends_with('/'))base.pop_back();if(base.ends_with("/messages"))url_=base+"/count_tokens";else{if(!base.ends_with("/v1"))base+="/v1";url_=base+"/messages/count_tokens";}}
// The counted body must state the mode the run actually uses: the runner
// streams with reasoning off, so the request carries no thinking block. This
// endpoint otherwise assumes thinking mode as soon as tools are present and
// rejects an assistant message without one, which would leave every real-token
// column empty. Input token counts do not depend on the flag.
Result<std::uint64_t> HttpTokenCounter::count(const JsonValue&r){auto body=r;body.as_object().erase("max_tokens");body.as_object().erase("stream");if(!body.contains("thinking"))body["thinking"]=JsonValue::Object{{"type","disabled"}};body["model"]=model_id_;HttpClient client;auto result=client.post(url_,{{"x-api-key",api_key_},{"anthropic-version","2023-06-01"},{"Content-Type","application/json"}},dump_json(body),std::chrono::seconds(45));if(!result)return Result<std::uint64_t>::failure(result.error());if(result.value().status!=200)return Result<std::uint64_t>::failure(make_error(ErrorCategory::ModelTransport,"token_count_unavailable","count_tokens returned HTTP "+std::to_string(result.value().status)));auto j=parse_json(result.value().body);if(!j||!j.value().find("input_tokens")||!j.value().at("input_tokens").is_integer()||j.value().at("input_tokens").integer_or()<0)return Result<std::uint64_t>::failure(make_error(ErrorCategory::ModelProtocol,"token_count_invalid","count response lacks input_tokens"));return Result<std::uint64_t>::success(static_cast<std::uint64_t>(j.value().at("input_tokens").as_integer()));}
RecordingProvider::RecordingProvider(std::shared_ptr<ai::IModelProvider>p,std::uint64_t cap):inner_(std::move(p)),max_calls_(cap){}
std::string_view RecordingProvider::id()const noexcept{return inner_->id();}
Result<ai::AssistantMessage> RecordingProvider::stream(const ai::ModelDescriptor&m,const ai::Context&c,const ai::StreamOptions&o,const ai::AssistantDeltaSink&s,std::stop_token t){std::size_t index;{std::lock_guard lock(mutex_);if(calls_.size()>=max_calls_)return Result<ai::AssistantMessage>::failure(make_error(ErrorCategory::Validation,"benchmark_budget_exceeded","model call budget exhausted"));index=calls_.size();ProviderCall call;call.model=m;call.context=c;calls_.push_back(call);}auto start=std::chrono::steady_clock::now();auto opts=o;opts.max_retries=0;auto res=inner_->stream(m,c,opts,s,t);{std::lock_guard lock(mutex_);auto&call=calls_[index];call.latency_ms=static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count());call.succeeded=res.has_value();if(res){call.response_text=ai::message_text(ai::AgentMessage(res.value()));call.stop_reason=res.value().stop_reason;call.usage=res.value().usage;}else{call.error_code=res.error().code;call.error_message=res.error().message;}}return res;}
std::vector<ProviderCall> RecordingProvider::calls()const{std::lock_guard lock(mutex_);return calls_;}
std::uint64_t RecordingProvider::calls_made()const noexcept{std::lock_guard lock(mutex_);return calls_.size();}
JsonValue AttemptRecord::to_json()const{JsonValue::Object j{{"scenario",scenario},{"group",group},{"repeat",repeat},{"stage",stage},{"status",status},{"error_code",error_code},{"error_message",error_message},{"summary_latency_ms",summary_latency_ms},{"continuation_latency_ms",continuation_latency_ms}};
#define OPT(field) j[#field]=field?JsonValue(*field):JsonValue(nullptr)
OPT(est_before);OPT(est_after);OPT(real_before);OPT(real_after);OPT(bytes_before);OPT(bytes_after);OPT(est_summary_input);OPT(est_history_before);OPT(fr);OPT(kfr);OPT(hfr);OPT(cp);OPT(cp_automatic);
#undef OPT
JsonValue::Array gates;for(auto&f:gate_failures)gates.push_back(f);j["gate_failures"]=gates;j["summary_usage"]=summary_usage?usage_json(*summary_usage):JsonValue(nullptr);j["continuation_usage"]=continuation_usage?usage_json(*continuation_usage):JsonValue(nullptr);j["compaction_status"]=compaction_status;j["structure_status"]=structure_status;j["continuation_status"]=continuation_status;
const bool usable = group != "B2" || (compaction_status == "succeeded" && structure_status == "passed" && gate_failures.empty());
j["raw_cr"] = est_before && est_after && *est_before ? JsonValue(1.0-static_cast<double>(*est_after)/static_cast<double>(*est_before)) : JsonValue(nullptr);
j["effective_cr"] = usable ? j["raw_cr"] : JsonValue(0.0);
j["quality_scope"]="automatic evidence only; semantic review pending";return j;}
int run_effect_benchmark(const std::vector<Fixture>&fixtures,const BenchmarkConfig&cfg,const RunnerOptions&opt,const RunnerDependencies&deps,const std::filesystem::path&out){try{
if(!deps.provider||opt.repeats<1||opt.repeats>3||cfg.max_model_requests>102)throw std::runtime_error("invalid runner configuration");
if(std::filesystem::exists(out/"manifest.json"))throw std::runtime_error("run already exists; never overwrite results");
std::filesystem::create_directories(out/"artifacts");
auto recorder=std::make_shared<RecordingProvider>(deps.provider,cfg.max_model_requests);
ai::ModelDescriptor model{opt.model_label.empty()?"bench-model":opt.model_label,"benchmark",opt.protocol_label.empty()?"anthropic-messages":opt.protocol_label,opt.provider_label,"",false,true,true,cfg.window,cfg.continuation_max_tokens,{}};
JsonValue manifest=JsonValue::Object{{"run_id",opt.run_id},{"model",model.id},{"protocol",model.api},{"provider",model.provider},{"code_version",opt.code_version},{"window_logical",cfg.window},{"reserve",cfg.reserve},{"keep",cfg.keep},{"summary_tokens",cfg.summary_tokens},{"seed",cfg.seed},{"repeats",opt.repeats},{"max_model_requests",cfg.max_model_requests},{"calls_made",0},{"summary_prompt_sha256",sha256_hex(harness::compaction::summary_system_prompt())},{"temperature","not exposed by Runi provider"},{"sampling_seed","not exposed by Runi provider"},{"status","preflight"}};save(out/"manifest.json",dump_json(manifest));
// Preflight every B0 checkpoint including the continuation prompt. No model
// inference is sent when the chosen counter cannot verify the capacity.
JsonValue::Array checks;bool preflight_ok=true;std::string preflight_error;
for(auto&f:fixtures){if(f.kind!="effect"||(!opt.scenarios.empty()&&std::find(opt.scenarios.begin(),opt.scenarios.end(),f.id)==opt.scenarios.end()))continue;for(std::size_t stage=0;stage<=f.stages.size();++stage){auto c=build_continuation_context(f,messages_through_stage(f,stage));auto req=request(model,c);auto count=deps.counter?deps.counter->count(req):Result<std::uint64_t>::failure(make_error(ErrorCategory::Configuration,"counter_missing","No model-specific token counter"));checks.push_back(JsonValue::Object{{"scenario",f.id},{"stage",stage+1},{"request_sha256",sha256_hex(dump_json(req))},{"input_tokens",count?JsonValue(count.value()):JsonValue(nullptr)},{"error",count?"":count.error().message}});if(!count||count.value()+cfg.continuation_max_tokens>opt.actual_context_window){preflight_ok=false;preflight_error=count?"B0 exceeds actual model window":count.error().message;break;}}if(!preflight_ok)break;}
save(out/"preflight.json",dump_json(checks));if(!preflight_ok){manifest["status"]="blocked_preflight";manifest["error"]=preflight_error;save(out/"manifest.json",dump_json(manifest));save(out/"attempts.jsonl","");write_run_report(out);return 2;}
std::ofstream attempts(out/"attempts.jsonl",std::ios::binary);ai::StreamOptions stream;stream.max_retries=0;stream.reasoning=ai::ThinkingLevel::Off;
for(int repeat=0;repeat<opt.repeats;++repeat)for(const auto& original:fixtures){if(original.kind!="effect"||(!opt.scenarios.empty()&&std::find(opt.scenarios.begin(),opt.scenarios.end(),original.id)==opt.scenarios.end()))continue;
for(int order=0;order<3;++order){const auto group="B"+std::to_string((order+repeat)%3);auto f=original;auto active=f.messages;bool dependency_failed=false;const auto tools=f.tool_handles();
for(int stage=1;stage<=f.checkpoint_count();++stage){if(stage>1)active.insert(active.end(),f.stages[static_cast<std::size_t>(stage-2)].messages.begin(),f.stages[static_cast<std::size_t>(stage-2)].messages.end());auto before=active;
AttemptRecord rec;rec.scenario=f.id;rec.group=group;rec.repeat=repeat;rec.stage=stage;rec.status="ok";auto dir=out/"artifacts"/(f.id+"_"+group+"_r"+std::to_string(repeat)+"_s"+std::to_string(stage));save(dir/"context_before.json",dump_json(ms_json(before)));
// AgentSession adds cwd even to custom prompts. Use exactly its assembled
// system prompt for all three groups and all measurement denominators.
auto system=f.system_prompt;const auto suffix="\nCurrent working directory: "+std::filesystem::absolute(".").lexically_normal().generic_string();if(!system.ends_with(suffix))system+=suffix;f.system_prompt=system;
const auto full=messages_through_stage(original,static_cast<std::size_t>(stage-1));const auto denominator=stage>1&&stage==f.checkpoint_count()?full:before;
rec.est_before=harness::compaction::estimate_request_tokens(system,tools,denominator);rec.bytes_before=bytes(request(model,context(f,denominator)));
if(dependency_failed){rec.compaction_status="skipped_dependency";rec.status="skipped_dependency";rec.error_code="earlier_compaction_failed";}
else if(group=="B1")active=build_ablation_context(active,cfg);
else if(group=="B2"){rec.compaction_status="succeeded";
    auto m=model;m.context_window=cfg.window;harness::AgentSessionOptions o(m,recorder,harness::SessionManager::in_memory("."));o.resources.custom_system_prompt=original.system_prompt;o.tools=tools;o.auto_compaction=false;o.compaction_keep_tokens=cfg.keep;o.compaction_reserve_tokens=cfg.reserve;o.compaction_summary_tokens=cfg.summary_tokens;o.compaction_threshold_ratio=cfg.ratio;o.stream_options=stream;for(auto&x:active){auto ok=o.session.append_message(x);if(!ok)throw std::runtime_error("fixture append failed");}harness::AgentSession session(std::move(o));const auto call_start=recorder->calls_made();auto result=session.compact();active=session.state().messages;auto calls=recorder->calls();if(calls.size()>call_start){const auto&call=calls.back();rec.summary=call.response_text;rec.summary_latency_ms=call.latency_ms;rec.summary_usage=call.usage;save(dir/"summary_input.json",dump_json(request(call.model,call.context)));save(dir/"summary.txt",call.response_text);std::vector<ai::AgentMessage> sm;for(auto&msg:call.context.messages)std::visit([&](const auto&v){sm.emplace_back(v);},msg);rec.est_summary_input=harness::compaction::estimate_request_tokens(call.context.system_prompt,{},sm);}
    if(!result){rec.compaction_status="failed";rec.status="compaction_failed";rec.error_code=result.error().code;rec.error_message=result.error().message;dependency_failed=true;}
}
rec.est_after=harness::compaction::estimate_request_tokens(system,tools,active);auto final_request=request(model,context(f,active));rec.bytes_after=bytes(final_request);save(dir/"context_after.json",dump_json(ms_json(active)));save(dir/"final_request.json",dump_json(final_request));
if(deps.counter){auto a=deps.counter->count(request(model,context(f,denominator))),b=deps.counter->count(final_request);if(a)rec.real_before=a.value();if(b)rec.real_after=b.value();}
if(rec.status=="ok"){
    auto scores=score_facts(f,active,stage);rec.fr=scores.fr();rec.kfr=scores.kfr();rec.hfr=scores.hfr();save(dir/"facts.json",dump_json(fact_json(scores)));
    if(group=="B2"){rec.gate_failures=check_structure_gates(f,before,active,cfg,final_request).failures;if(*rec.est_after>cfg.input_budget())rec.gate_failures.push_back("input budget exceeded");if(*rec.est_after>=harness::compaction::estimate_request_tokens(system,tools,before))rec.gate_failures.push_back("context did not shrink");rec.structure_status=rec.gate_failures.empty()?"passed":"failed";}
    if(stage==f.checkpoint_count()){
        rec.continuation_status="succeeded";auto c=build_continuation_context(f,active);const auto continuation_start=recorder->calls_made();auto result=recorder->stream(model,c,stream,{},{});auto calls=recorder->calls();if(calls.size()>continuation_start)rec.continuation_latency_ms=calls.back().latency_ms;save(dir/"continuation_request.json",dump_json(request(model,c)));if(!result){rec.continuation_status="failed";rec.status="continuation_failed";rec.error_code=result.error().code;rec.error_message=result.error().message;}else{rec.continuation_usage=result.value().usage;const auto output=ai::message_text(ai::AgentMessage(result.value()));save(dir/"continuation.txt",output);auto scored=score_continuation(f,result.value().stop_reason==ai::StopReason::Stop?output:"");if(result.value().stop_reason==ai::StopReason::Length)scored.status="truncated";rec.cp_automatic=scored.cp();if(std::none_of(scored.probes.begin(),scored.probes.end(),[](const auto&p){return p.reason=="pending_review";}))rec.cp=scored.cp();else rec.continuation_status="pending_review";save(dir/"probes.json",dump_json(probes_json(scored)));}
    }
}
auto row=rec.to_json();row["final_checkpoint"]=stage==f.checkpoint_count();row["local_est_before"]=harness::compaction::estimate_request_tokens(system,tools,before);attempts<<dump_json(row)<<'\n';attempts.flush();manifest["calls_made"]=recorder->calls_made();manifest["status"]="running";save(out/"manifest.json",dump_json(manifest));
}}}
manifest["status"]="complete_pending_review";manifest["calls_made"]=recorder->calls_made();save(out/"manifest.json",dump_json(manifest));attempts.close();return write_run_report(out);
}catch(const std::exception&e){save(out/"runner_error.txt",e.what());return 2;}}
} // namespace
