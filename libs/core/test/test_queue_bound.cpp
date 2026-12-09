#include <catch2/catch.hpp>

#include "rtbot/Collector.h"
#include "rtbot/Input.h"
#include "rtbot/Join.h"
#include "rtbot/Pipeline.h"
#include "rtbot/TriggerSet.h"

using namespace rtbot;

namespace {
// An operator that never consumes its inputs, so whatever reaches its queues waits there.
class StalledProbe : public Operator {
 public:
  explicit StalledProbe(std::string id) : Operator(std::move(id)) {
    add_data_port<NumberData>();
    add_control_port<NumberData>();
    add_output_port<NumberData>();
  }
  std::string type_name() const override { return "StalledProbe"; }

  void send(timestamp_t time, bool debug) {
    execute(debug);
    emit_output(0, create_message<NumberData>(time, NumberData{1}), debug);
  }

  void send_batch(timestamp_t first, timestamp_t last, bool debug) {
    execute(debug);
    std::vector<std::unique_ptr<BaseMessage>> batch;
    for (timestamp_t t = first; t <= last; ++t) batch.push_back(create_message<NumberData>(t, NumberData{1}));
    emit_output(0, std::move(batch), debug);
  }

 protected:
  void process_data(bool) override {}
};
}  // namespace

TEST_CASE("Operators leave at most 1440 messages waiting per queue by default", "[queue_bound]") {
  REQUIRE(kDefaultMaxQueueMessages == 1440);
  StalledProbe probe("probe");
  REQUIRE(probe.max_queue_messages() == 1440);

  for (timestamp_t t = 1; t <= 2000; ++t) {
    probe.receive_data(create_message<NumberData>(t, NumberData{1}), 0);
    probe.receive_control(create_message<NumberData>(t, NumberData{1}), 0);
    probe.execute();
    probe.trim_input_queues();
  }
  for (auto* queue : {&probe.get_data_queue(0), &probe.get_control_queue(0)}) {
    REQUIRE(queue->size() == 1440);
    REQUIRE(queue->front()->time == 561);
    REQUIRE(queue->back()->time == 2000);
  }
}

TEST_CASE("Messages still waiting after a pass are dropped oldest first", "[queue_bound]") {
  for (bool batch : {false, true}) {
    for (bool debug : {false, true}) {
      for (auto kind : {PortKind::DATA, PortKind::CONTROL}) {
        auto parent = std::make_shared<StalledProbe>("parent");
        auto child = std::make_shared<StalledProbe>("child");
        child->set_max_queue_messages(4);
        parent->connect(child, 0, 0, kind);

        if (batch) {
          parent->send_batch(1, 10, debug);
        } else {
          for (timestamp_t t = 1; t <= 10; ++t) parent->send(t, debug);
        }
        child->trim_input_queues();

        auto& queue = kind == PortKind::DATA ? child->get_data_queue(0) : child->get_control_queue(0);
        REQUIRE(queue.size() == 4);
        REQUIRE(queue.front()->time == 7);
        REQUIRE(queue.back()->time == 10);
      }
    }
  }
}

TEST_CASE("A join stays bounded while one input is missing and resumes when it returns", "[queue_bound]") {
  auto join = std::make_shared<Join>("join", std::vector<std::string>{"number", "number"});
  auto sink = std::make_shared<Collector>("sink", std::vector<std::string>{"number", "number"});
  join->set_max_queue_messages(5);
  join->connect(sink, 0, 0);
  join->connect(sink, 1, 1);

  for (timestamp_t t = 1; t <= 100; ++t) {
    join->receive_data(create_message<NumberData>(t, NumberData{double(t)}), 0);
    join->execute();
    join->trim_input_queues();
    REQUIRE(join->get_data_queue(0).size() <= 5);
  }
  REQUIRE(join->get_data_queue(0).size() == 5);
  REQUIRE(join->get_data_queue(0).front()->time == 96);
  REQUIRE(sink->get_data_queue(0).empty());

  join->receive_data(create_message<NumberData>(100, NumberData{7}), 1);
  join->execute();
  REQUIRE(sink->get_data_queue(0).size() == 1);
  REQUIRE(sink->get_data_queue(0).front()->time == 100);
}

TEST_CASE("A burst longer than the bound passes through an operator that consumes it", "[queue_bound]") {
  auto input = std::make_shared<Input>("input", std::vector<std::string>{"number"});
  auto sink = std::make_shared<Collector>("sink", std::vector<std::string>{"number"});
  input->set_max_queue_messages(10);
  input->connect(sink);

  for (timestamp_t t = 1; t <= 500; ++t) input->receive_data(create_message<NumberData>(t, NumberData{double(t)}), 0);
  input->execute();
  input->trim_input_queues();

  REQUIRE(input->get_data_queue(0).empty());
  REQUIRE(sink->get_data_queue(0).size() == 500);
  REQUIRE(sink->get_data_queue(0).front()->time == 1);
}

TEST_CASE("Restoring a state with longer queues keeps the newest messages", "[queue_bound]") {
  StalledProbe saved("saved");
  saved.set_max_queue_messages(0);
  for (timestamp_t t = 1; t <= 10; ++t) {
    saved.receive_data(create_message<NumberData>(t, NumberData{double(t)}), 0);
    saved.receive_control(create_message<NumberData>(t, NumberData{double(t)}), 0);
  }

  StalledProbe restored("restored");
  restored.set_max_queue_messages(3);
  restored.restore_data_from_json(saved.collect());
  for (auto* queue : {&restored.get_data_queue(0), &restored.get_control_queue(0)}) {
    REQUIRE(queue->size() == 3);
    REQUIRE(queue->front()->time == 8);
    REQUIRE(queue->back()->time == 10);
  }

  // What is saved afterwards is the bounded state, and it restores unchanged.
  StalledProbe again("again");
  again.set_max_queue_messages(3);
  again.restore_data_from_json(restored.collect());
  REQUIRE(again.get_data_queue(0).size() == 3);
  REQUIRE(again.get_data_queue(0).front()->time == 8);
}

TEST_CASE("The bound can be lifted or tightened on a live operator", "[queue_bound]") {
  StalledProbe probe("probe");
  probe.set_max_queue_messages(0);
  for (timestamp_t t = 1; t <= 3000; ++t) probe.receive_data(create_message<NumberData>(t, NumberData{1}), 0);
  probe.execute();
  probe.trim_input_queues();
  REQUIRE(probe.get_data_queue(0).size() == 3000);

  probe.set_max_queue_messages(10);
  REQUIRE(probe.get_data_queue(0).size() == 10);
  REQUIRE(probe.get_data_queue(0).front()->time == 2991);
}

TEST_CASE("Collectors keep every message they are sent", "[queue_bound]") {
  auto parent = std::make_shared<StalledProbe>("parent");
  auto sink = std::make_shared<Collector>("sink", std::vector<std::string>{"number"});
  REQUIRE(sink->max_queue_messages() == 0);
  parent->connect(sink);
  parent->send_batch(1, 20000, false);
  sink->trim_input_queues();
  REQUIRE(sink->get_data_queue(0).size() == 20000);
}

TEST_CASE("Operators inside a TriggerSet are bounded with it", "[queue_bound]") {
  // The inner join only ever receives its first input, so it can never emit.
  auto join = std::make_shared<Join>("join", std::vector<std::string>{"number", "number"});
  join->set_max_queue_messages(5);
  TriggerSet trigger_set("ts", "number", "number");
  trigger_set.register_operator(join);
  trigger_set.set_entry("join");
  trigger_set.set_output("join", 0);

  for (timestamp_t t = 1; t <= 100; ++t) {
    trigger_set.receive_data(create_message<NumberData>(t, NumberData{double(t)}), 0);
    trigger_set.execute();
    trigger_set.trim_input_queues();
    REQUIRE(join->get_data_queue(0).size() <= 5);
  }
  REQUIRE(trigger_set.get_data_queue(0).empty());
  REQUIRE(join->get_data_queue(0).size() == 5);
  REQUIRE(join->get_data_queue(0).front()->time == 96);
}

TEST_CASE("Operators inside a Pipeline are bounded with it", "[queue_bound]") {
  // The inner join only ever receives its first input, so it can never emit.
  auto join = std::make_shared<Join>("join", std::vector<std::string>{"number", "number"});
  join->set_max_queue_messages(5);
  Pipeline pipeline("pipe", std::vector<std::string>{"number"}, std::vector<std::string>{"number"});
  pipeline.register_operator(join);
  pipeline.set_entry("join");
  pipeline.add_output_mapping("join", 0, 0);

  for (timestamp_t t = 1; t <= 100; ++t) {
    // Same key on the control port throughout, so the segment never closes and resets.
    pipeline.receive_data(create_message<NumberData>(t, NumberData{double(t)}), 0);
    pipeline.receive_control(create_message<NumberData>(t, NumberData{1}), 0);
    pipeline.execute();
    pipeline.trim_input_queues();
    REQUIRE(join->get_data_queue(0).size() <= 5);
  }
  REQUIRE(pipeline.get_data_queue(0).empty());
  REQUIRE(join->get_data_queue(0).size() == 5);
  REQUIRE(join->get_data_queue(0).front()->time == 96);
}
