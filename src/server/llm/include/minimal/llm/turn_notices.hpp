#pragma once

// The tagged User-role notices core writes into a turn for the model to read.
// Out of message.hpp so their wording, which changes often, recompiles only
// the TUs that write or recognize a notice.

#include <string>
#include <string_view>

#include "minimal/common/notice_tags.hpp"
#include "minimal/llm/message.hpp"

namespace minimal::llm {

// Late results of non-blocking subagents and background tasks. The spawn call
// was already answered (with its "started" ack), so the finished result can NOT
// ride a second tool_result for the same tool_use_id: the APIs require every
// tool_result to answer a tool_use in the immediately preceding assistant
// message, and reject the request otherwise. It arrives as a plain notification
// instead, tagged (common::kTaskResultTag) so it is never mistaken for
// something the user typed (agent::IsUserTextMessage ignores it: not a rewind
// target, not a steer, no wake).

// The opening of the notification for `tool_use_id`, up to and including the
// id's closing quote -- what finds a staged one again (InjectionQueue::
// ClaimTaskResult), spelled once so the two cannot drift.
std::string TaskResultOpening(const std::string& tool_use_id);

llm::Message MakeTaskResultMessage(const std::string& tool_use_id, bool is_error,
                                   const std::string& text);

// The last round of a bounded loop (a subagent's `steps`). Stopping after the
// final tool round instead would end the turn on tool results with no answer,
// and every finding the loop had made would be lost; this round keeps its
// request as it was -- the notice is the nudge, and a call to a tool that
// does not end the turn is answered unrun -- so the budget ends in a report.
// Tagged, like a task result (common::kFinalRoundTag), so it is never
// mistaken for something the user typed.

// "This turn's": the notice stays in the history, and a resumed session's next
// turn has a fresh budget -- worded as the session's, it read as "no more
// rounds, ever" to the model continuing the task.
//
// `through_tool`: the preset can only answer through a call (a node's
// submit_result) and is offered a tool that ends the turn -- then the notice
// asks for that call rather than for prose. "A partial answer is valid" does not
// carry over: the submitting tool's schema may be strict, with no room for
// a gap but an invented value, so the notice names the failure exit instead
// (conditionally -- core does not know the preset grants one).
// `ending_tools`: the offered tools that end the turn, already listed ("`a`
// or `b`"). The round runs only calls to tools that end the turn
// (agent_loop.cpp) and these are the ones the model can see, so the notice
// names them. Empty: none is offered, and every call to a registered tool
// is refused.
// `set_form`: a preset whose reply has a set form
// (AgentPreset::response_format): the notice asks for the result in that
// form, not for a free report -- "a partial answer is valid" does not carry
// over there either.
llm::Message MakeFinalRoundMessage(bool through_tool = false,
                                   std::string_view ending_tools = {}, bool set_form = false);

// The result round: a preset whose reply has a set form, on a provider that
// cannot enforce it beside callable tools, ended its turn in a reply that is
// not in that form. One more request follows with tools off and the form
// enforced, after this notice -- tagged as the turn's final round, which it
// is. Like the set-form final round, it points at a failure form the
// preset's instructions may give (core does not know whether they do).
llm::Message MakeResultRoundMessage();

// A `tool_choice: final` or `required` turn the model ended without a call
// (in prose, or in thinking alone): the turn's contract is that it ends
// through a tool call (the node plugin's submit_result), so one more request
// follows, with this notice and a call required -- on a last round, the
// narrowed yank that follows its nudge (agent_loop.cpp). Tagged, like the
// final-round notice (common::kTurnEndTag), so it is never mistaken for
// something the user typed.

// Core does not know whether the preset has a tool for failing a task (a
// node gets the node plugin's report_failure; another `tool_choice: final`
// preset may have none), so the failure exit is named conditionally. No
// "submit a partial result" fallback: a strict result schema rejects one, and
// the model would be pushed to fill the gaps with invented values.
llm::Message MakeTurnEndReminderMessage();

}  // namespace minimal::llm
