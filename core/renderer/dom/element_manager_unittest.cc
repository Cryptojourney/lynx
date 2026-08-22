// Copyright 2022 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#define private public
#define protected public

#include "core/renderer/dom/element_manager.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "base/include/fml/synchronization/waitable_event.h"
#include "base/include/fml/thread.h"
#include "core/base/threading/task_runner_manufactor.h"
#include "core/renderer/css/css_fragment_decorator.h"
#include "core/renderer/css/shared_css_fragment.h"
#include "core/renderer/dom/element.h"
#include "core/renderer/dom/element_manager_delegate.h"
#include "core/renderer/dom/element_property.h"
#include "core/renderer/dom/fiber/list_element.h"
#include "core/renderer/dom/fiber/page_element.h"
#include "core/renderer/dom/fiber/raw_text_element.h"
#include "core/renderer/dom/fiber/view_element.h"
#include "core/renderer/dom/fiber/wrapper_element.h"
#include "core/renderer/dom/fragment/display_list.h"
#include "core/renderer/dom/fragment/event/platform_event_bundle.h"
#include "core/renderer/tasm/react/testing/mock_painting_context.h"
#include "core/renderer/ui_wrapper/painting/native_painting_context.h"
#include "core/shell/dynamic_ui_operation_queue.h"
#include "core/shell/tasm_operation_queue.h"
#include "core/shell/testing/mock_tasm_delegate.h"
#include "third_party/googletest/googletest/include/gtest/gtest.h"

namespace lynx {
namespace tasm {
namespace testing {
static constexpr int32_t kWidth = 1080;
static constexpr int32_t kHeight = 1920;
static constexpr float kDefaultLayoutsUnitPerPx = 1.f;
static constexpr double kDefaultPhysicalPixelsPerLayoutUnit = 1.f;

class ScopedExternalBoolEnv {
 public:
  ScopedExternalBoolEnv(LynxEnv::Key key, bool value) : key_(key) {
    auto& env = LynxEnv::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(env.external_env_mutex_);
    auto it = env.external_env_map_.find(key_);
    if (it != env.external_env_map_.end()) {
      previous_value_ = it->second;
    }
    env.external_env_map_[key_] =
        value ? LynxEnv::kLocalEnvValueTrue : LynxEnv::kLocalEnvValueFalse;
  }

  ~ScopedExternalBoolEnv() {
    auto& env = LynxEnv::GetInstance();
    std::lock_guard<std::recursive_mutex> lock(env.external_env_mutex_);
    if (previous_value_) {
      env.external_env_map_[key_] = *previous_value_;
    } else {
      env.external_env_map_.erase(key_);
    }
  }

 private:
  LynxEnv::Key key_;
  std::optional<std::string> previous_value_;
};

class RecordingMockPaintingContext : public MockPaintingContext,
                                     public NativePaintingContext {
 public:
  void RecordInitialLynxUITreeForReplay(
      std::vector<InitialLynxUITreeNodeForReplay> nodes) override {
    initial_tree_nodes_ = std::move(nodes);
  }

  void Flush() override {
    if (on_flush_) {
      on_flush_();
    }
    if (ui_operation_queue_) {
      ui_operation_queue_->Flush();
    }
    MockPaintingContext::Flush();
  }

  void SetUIOperationQueue(
      const std::shared_ptr<shell::UIOperationQueueInterface>& queue) override {
    ui_operation_queue_ = queue;
  }

  NativePaintingContext* CastToNativeCtx() override { return this; }

  void OnFirstScreen() override {
    if (on_first_screen_) {
      on_first_screen_();
    }
  }

  void FinishTasmOperation(
      const std::shared_ptr<PipelineOptions>& options) override {}

  void FinishLayoutOperation(
      const std::shared_ptr<PipelineOptions>& options) override {}

  void CreatePlatformRenderer(
      int id, PlatformRendererType type,
      const fml::RefPtr<PropBundle>& init_data,
      const PlatformRendererInitConfig& init_config) override {
    EnqueueCreatePlatformRendererOperation();
  }

  void CreatePlatformExtendedRenderer(
      int id, const base::String& tag_name,
      const fml::RefPtr<PropBundle>& init_data,
      const PlatformRendererInitConfig& init_config) override {
    ++create_platform_extended_renderer_enqueue_count_;
    EnqueueCreatePlatformRendererOperation();
  }

  void UpdateDisplayList(int id, DisplayList list) override {}

  fml::RefPtr<PaintImage> CreateImage(int id, base::String src,
                                      const ImagePaintInfo& paint_info,
                                      float width, float height,
                                      int32_t event_mask,
                                      bool disable_default_resize) override {
    return nullptr;
  }

  void UpdateTextBundle(int id, intptr_t bundle) override {}
  void DestroyTextBundle(int id) override {}
  void ReconstructEventTargetTreeRecursively() override {}
  void UpdatePlatformEventBundle(int id, PlatformEventBundle bundle) override {}

  void EnqueueCreatePlatformRendererOperation() {
    ++create_platform_renderer_enqueue_count_;
    if (!ui_operation_queue_) {
      return;
    }
    ui_operation_queue_->Enqueue([this]() {
      ++create_platform_renderer_execute_count_;
      if (on_create_platform_renderer_) {
        on_create_platform_renderer_();
      }
    });
  }

  std::function<void()> on_flush_;
  std::function<void()> on_first_screen_;
  std::function<void()> on_create_platform_renderer_;
  std::shared_ptr<shell::UIOperationQueueInterface> ui_operation_queue_;
  std::atomic_uint32_t create_platform_renderer_enqueue_count_{0};
  std::atomic_uint32_t create_platform_renderer_execute_count_{0};
  std::atomic_uint32_t create_platform_extended_renderer_enqueue_count_{0};
  std::vector<InitialLynxUITreeNodeForReplay> initial_tree_nodes_;
};

class NoOpElementManagerDelegate : public ElementManagerDelegate {
 public:
  void LoadFrameBundle(const std::string& src, FrameElement* element) override {
  }

  void DidFrameBundleLoaded(
      const LazyBundleLoader::CallBackInfo& callback_info) override {}

  void OnFrameRemoved(FrameElement* element) override {}

  PipelineContext* GetCurrentPipelineContext() override { return nullptr; }

  PipelineContext* CreateAndUpdateCurrentPipelineContext(
      const std::shared_ptr<PipelineOptions>& pipeline_options,
      bool is_major_updated) override {
    return nullptr;
  }

  void SendGlobalEvent(const std::string& event,
                       const lepus::Value& info) override {}

  void TriggerLepusGlobalEvent(const std::string& event,
                               const lepus::Value& info) override {}

  event::DispatchEventResult DispatchMessageEvent(
      fml::RefPtr<runtime::MessageEvent> event) override {
    return {event::EventCancelType::kNotCanceled, false};
  }

  bool EnableEventHandleRefactor() const override { return false; }
  bool SupportComponentJS() const override { return false; }
  runtime::MTSRuntime* GetDefaultEntryRuntime() const override {
    return nullptr;
  }
  runtime::MTSRuntime* GetEntryRuntime(
      const std::string& entry_name) const override {
    return nullptr;
  }
  std::string GetDefaultEntryLogicalName() const override { return {}; }

  EventResult FireElementWorkletAndRequestResolve(
      const std::string& component_id, const std::string& entry_name,
      const lepus::Value& callback, const lepus::Value& script,
      const lepus::Value& event_detail,
      const std::shared_ptr<worklet::LepusApiHandler>& task_handler,
      int32_t element_id,
      std::shared_ptr<PipelineOptions>& pipeline_options) override {
    return static_cast<EventResult>(0);
  }

  void OnLayoutAfter(PipelineLayoutData& data) override {}
};

const InitialLynxUITreeNodeForReplay* FindInitialTreeNode(
    const std::vector<InitialLynxUITreeNodeForReplay>& nodes, int id) {
  for (const auto& node : nodes) {
    if (node.id == id) {
      return &node;
    }
  }
  return nullptr;
}

class ElementManagerTest : public ::testing::Test {
 public:
  ElementManagerTest() {}
  ~ElementManagerTest() override {}
  std::unique_ptr<lynx::tasm::ElementManager> manager;
  std::shared_ptr<::testing::NiceMock<test::MockTasmDelegate>> tasm_mediator;
  RecordingMockPaintingContext* painting_context = nullptr;

  void SetUp() override { CreateManager(); }

  void CreateManager() {
    manager.reset();
    LynxEnvConfig lynx_env_config(kWidth, kHeight, kDefaultLayoutsUnitPerPx,
                                  kDefaultPhysicalPixelsPerLayoutUnit);
    tasm_mediator = std::make_shared<
        ::testing::NiceMock<lynx::tasm::test::MockTasmDelegate>>();
    auto painting_context_impl =
        std::make_unique<RecordingMockPaintingContext>();
    painting_context = painting_context_impl.get();
    manager = std::make_unique<lynx::tasm::ElementManager>(
        std::move(painting_context_impl), tasm_mediator.get(), lynx_env_config,
        tasm::PageOptions());
    auto config = std::make_shared<PageConfig>();
    config->SetEnableZIndex(true);
    manager->SetConfig(config);
  }
};

constexpr EmbeddedMode MakeEmbeddedMode(bool enable_text_service) {
  return static_cast<EmbeddedMode>(
      static_cast<int32_t>(EmbeddedMode::LAYOUT_IN_ELEMENT) |
      static_cast<int32_t>(EmbeddedMode::FRAGMENT_LAYER_RENDER) |
      (enable_text_service
           ? static_cast<int32_t>(EmbeddedMode::USE_TEXT_SERVICE)
           : 0));
}

constexpr EmbeddedMode kLayoutFragmentMode = MakeEmbeddedMode(false);
constexpr EmbeddedMode kLayoutFragmentTextMode = MakeEmbeddedMode(true);

enum class LayoutOrchestrationEvent { kFlush, kUIOperation, kLayout };

class LayoutOrchestrationRecorder {
 public:
  explicit LayoutOrchestrationRecorder(bool coordinate_overlap)
      : coordinate_overlap_(coordinate_overlap) {}

  void OnLayout() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      events_.emplace_back(LayoutOrchestrationEvent::kLayout);
      layout_thread_ = std::this_thread::get_id();
    }
    layout_on_concurrent_loop_ =
        base::TaskRunnerManufactor::IsOnConcurrentLoopWorker(
            base::ConcurrentTaskType::HIGH_PRIORITY);
    layout_entered_.Signal();

    if (coordinate_overlap_) {
      layout_wait_timed_out_ =
          release_layout_.WaitWithTimeout(fml::TimeDelta::FromSeconds(3));
    }
  }

  void OnFlush() {
    std::lock_guard<std::mutex> lock(mutex_);
    events_.emplace_back(LayoutOrchestrationEvent::kFlush);
  }

  void OnUIOperation() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      events_.emplace_back(LayoutOrchestrationEvent::kUIOperation);
      ui_operation_thread_ = std::this_thread::get_id();
    }

    if (coordinate_overlap_) {
      ui_operation_wait_timed_out_ =
          layout_entered_.WaitWithTimeout(fml::TimeDelta::FromSeconds(3));
      ui_operation_observed_layout_ = !ui_operation_wait_timed_out_;
      release_layout_.Signal();
    }
    ui_operation_executed_.Signal();
  }

  std::vector<LayoutOrchestrationEvent> Events() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_;
  }

  std::thread::id LayoutThread() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return layout_thread_;
  }

  std::thread::id UIOperationThread() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ui_operation_thread_;
  }

  bool LayoutOnConcurrentLoop() const { return layout_on_concurrent_loop_; }
  bool WaitForUIOperation() {
    return !ui_operation_executed_.WaitWithTimeout(
        fml::TimeDelta::FromSeconds(3));
  }
  bool UIOperationObservedLayout() const {
    return ui_operation_observed_layout_;
  }
  bool LayoutWaitTimedOut() const { return layout_wait_timed_out_; }
  bool UIOperationWaitTimedOut() const { return ui_operation_wait_timed_out_; }

 private:
  const bool coordinate_overlap_;
  mutable std::mutex mutex_;
  std::vector<LayoutOrchestrationEvent> events_;
  std::thread::id layout_thread_;
  std::thread::id ui_operation_thread_;
  fml::ManualResetWaitableEvent layout_entered_;
  fml::ManualResetWaitableEvent release_layout_;
  fml::ManualResetWaitableEvent ui_operation_executed_;
  std::atomic_bool layout_on_concurrent_loop_{false};
  std::atomic_bool ui_operation_observed_layout_{false};
  std::atomic_bool layout_wait_timed_out_{false};
  std::atomic_bool ui_operation_wait_timed_out_{false};
};

struct LayoutUIOperationOverlapParam {
  EmbeddedMode embedded_mode;
  base::ThreadStrategyForRendering thread_strategy;
  bool expect_concurrent_layout;
};

class ElementManagerUIOperationOverlapTest
    : public ElementManagerTest,
      public ::testing::WithParamInterface<LayoutUIOperationOverlapParam> {
 protected:
  void ConfigureManager(const LayoutUIOperationOverlapParam& param) {
    manager->SetElementManagerDelegate(&element_manager_delegate_);
    manager->page_options_.SetEmbeddedMode(param.embedded_mode);
    manager->SetThreadStrategy(param.thread_strategy);

    auto config = std::make_shared<PageConfig>();
    config->SetEnableFiberArch(true);
    config->SetEnableZIndex(true);
    manager->SetConfig(config);
  }

  void CreateAndFlushPage() {
    auto page = manager->CreateFiberPage("page", 11);
    page->FlushActionsAsRoot();
    manager->has_viewport_ready_ = true;
  }

  std::shared_ptr<shell::DynamicUIOperationQueue> SetUIOperationQueue(
      const LayoutUIOperationOverlapParam& param) {
    auto queue = std::make_shared<shell::DynamicUIOperationQueue>(
        param.thread_strategy, ui_thread_.GetTaskRunner());
    manager->painting_context()->SetUIOperationQueue(queue);
    return queue;
  }

  std::shared_ptr<LayoutOrchestrationRecorder> InstallRecorder(
      bool coordinate_overlap) {
    auto recorder =
        std::make_shared<LayoutOrchestrationRecorder>(coordinate_overlap);
    painting_context->on_flush_ = [recorder]() { recorder->OnFlush(); };
    painting_context->on_first_screen_ = [recorder]() { recorder->OnLayout(); };
    return recorder;
  }

 private:
  fml::Thread ui_thread_{"LayoutUIOperationOverlapUI"};
  NoOpElementManagerDelegate element_manager_delegate_;
};

std::string LayoutUIOperationOverlapParamName(
    const ::testing::TestParamInfo<LayoutUIOperationOverlapParam>& info) {
  const char* mode_name =
      info.param.embedded_mode == kLayoutFragmentMode ? "Mode12" : "Mode28";
  const char* strategy_name = "Unknown";
  switch (info.param.thread_strategy) {
    case base::ThreadStrategyForRendering::ALL_ON_UI:
      strategy_name = "AllOnUI";
      break;
    case base::ThreadStrategyForRendering::MOST_ON_TASM:
      strategy_name = "MostOnTasm";
      break;
    case base::ThreadStrategyForRendering::PART_ON_LAYOUT:
      strategy_name = "PartOnLayout";
      break;
    case base::ThreadStrategyForRendering::MULTI_THREADS:
      strategy_name = "MultiThreads";
      break;
  }
  return std::string(mode_name) + strategy_name;
}

TEST_F(ElementManagerTest, CreateFiberPage) {
  auto config = std::make_shared<PageConfig>();
  config->SetEnableFiberArch(true);
  manager->SetConfig(config);
  base::String component_id("21");
  int32_t css_id = 100;
  auto page = manager->CreateFiberPage(component_id, css_id);

  EXPECT_EQ(page->component_id().c_str(), component_id.c_str());
  EXPECT_TRUE(page->is_page());
  EXPECT_EQ(manager->GetComponent(component_id.str()), page.get());
}

TEST_F(ElementManagerTest,
       InitialTreeReplayUsesLayoutOnlyAncestorPlatformLayout) {
  auto config = std::make_shared<PageConfig>();
  config->SetEnableFiberArch(true);
  manager->SetConfig(config);

  auto page = manager->CreateFiberPage("page", 11);
  auto layout_only_parent = manager->CreateFiberView();
  layout_only_parent->computed_css_style()->SetOverflowDefaultVisible(true);
  layout_only_parent->has_layout_only_props_ = true;

  auto child = manager->CreateFiberView();
  child->MarkCanBeLayoutOnly(false);

  page->InsertNode(layout_only_parent);
  layout_only_parent->InsertNode(child);
  page->FlushActionsAsRoot();

  ASSERT_TRUE(layout_only_parent->IsLayoutOnly());
  ASSERT_FALSE(child->IsLayoutOnly());

  page->UpdateLayout(0, 0, kWidth, kHeight, {0}, {0}, {0}, nullptr, 0);
  layout_only_parent->UpdateLayout(10, 20, 100, 100, {0}, {0}, {0}, nullptr, 0);
  child->UpdateLayout(3, 4, 30, 40, {0}, {0}, {0}, nullptr, 0);
  page->element_container_impl()->UpdateLayout(page->left(), page->top());

  auto* child_painting_node =
      painting_context->node_map_.at(child->impl_id()).get();
  ASSERT_NE(child_painting_node, nullptr);
  EXPECT_FLOAT_EQ(child_painting_node->frame_.left_, 13);
  EXPECT_FLOAT_EQ(child_painting_node->frame_.top_, 24);

  manager->RecordCurrentLynxUITree();

  const auto* child_node = FindInitialTreeNode(
      painting_context->initial_tree_nodes_, child->impl_id());
  ASSERT_NE(child_node, nullptr);
  EXPECT_TRUE(child_node->has_parent);
  EXPECT_EQ(child_node->parent, page->impl_id());
  EXPECT_EQ(child_node->index, 0);
  EXPECT_FLOAT_EQ(child_node->x, child_painting_node->frame_.left_);
  EXPECT_FLOAT_EQ(child_node->y, child_painting_node->frame_.top_);
}

TEST_F(ElementManagerTest, InitialTreeReplayUsesZIndexHoistPlatformLayout) {
  auto config = std::make_shared<PageConfig>();
  config->SetEnableFiberArch(true);
  config->SetEnableZIndex(true);
  manager->SetConfig(config);

  auto page = manager->CreateFiberPage("page", 11);
  auto parent = manager->CreateFiberView();
  parent->MarkCanBeLayoutOnly(false);

  auto z_child = manager->CreateFiberView();
  z_child->MarkCanBeLayoutOnly(false);
  z_child->SetStyle(CSSPropertyID::kPropertyIDZIndex, lepus::Value(1));

  page->InsertNode(parent);
  parent->InsertNode(z_child);
  page->FlushActionsAsRoot();

  ASSERT_EQ(z_child->element_container_impl()->parent(),
            page->element_container_impl());

  page->UpdateLayout(0, 0, kWidth, kHeight, {0}, {0}, {0}, nullptr, 0);
  parent->UpdateLayout(50, 60, 100, 100, {0}, {0}, {0}, nullptr, 0);
  z_child->UpdateLayout(7, 8, 30, 40, {0}, {0}, {0}, nullptr, 0);
  page->element_container_impl()->UpdateLayout(page->left(), page->top());

  auto* z_child_painting_node =
      painting_context->node_map_.at(z_child->impl_id()).get();
  ASSERT_NE(z_child_painting_node, nullptr);
  EXPECT_FLOAT_EQ(z_child_painting_node->frame_.left_, 57);
  EXPECT_FLOAT_EQ(z_child_painting_node->frame_.top_, 68);

  manager->RecordCurrentLynxUITree();

  const auto* z_child_node = FindInitialTreeNode(
      painting_context->initial_tree_nodes_, z_child->impl_id());
  ASSERT_NE(z_child_node, nullptr);
  EXPECT_TRUE(z_child_node->has_parent);
  EXPECT_EQ(z_child_node->parent, page->impl_id());
  EXPECT_FLOAT_EQ(z_child_node->x, z_child_painting_node->frame_.left_);
  EXPECT_FLOAT_EQ(z_child_node->y, z_child_painting_node->frame_.top_);
}

TEST_F(ElementManagerTest, CreateFiberNode) {
  base::String tag("view");
  auto node = manager->CreateFiberNode(tag);

  EXPECT_EQ(node->GetTag(), tag.str());
}

TEST_F(ElementManagerTest, ExternalMemorySnapshotUsesRepresentativeSize) {
  manager->config_->SetEnableFiberArch(true);
  EXPECT_EQ(manager->node_manager()->GetExternalMemorySnapshot().total_size, 0);

  auto page = manager->CreateFiberPage("page", 11);
  auto attached = manager->CreateFiberNode("view");
  auto detached = manager->CreateFiberNode("view");
  page->InsertNode(attached);

  const int64_t unit_size = attached->GetMemoryUsage();
  auto snapshot = manager->node_manager()->GetExternalMemorySnapshot();
  EXPECT_EQ(snapshot.total_size, 3 * unit_size);
  EXPECT_EQ(snapshot.garbage_size, unit_size);

  page->InsertNode(detached);
  snapshot = manager->node_manager()->GetExternalMemorySnapshot();
  EXPECT_EQ(snapshot.total_size, 3 * unit_size);
  EXPECT_EQ(snapshot.garbage_size, 0);

  page->RemoveNode(attached);
  snapshot = manager->node_manager()->GetExternalMemorySnapshot();
  EXPECT_EQ(snapshot.total_size, 3 * unit_size);
  EXPECT_EQ(snapshot.garbage_size, unit_size);
}

TEST_F(ElementManagerTest,
       NonMoveRemovalsRequestExternalMemoryReportOncePerPatching) {
  auto* platform_ref = static_cast<MockPaintingContextPlatformRef*>(
      manager->painting_context()->impl()->GetPlatformRef().get());

  manager->painting_context()->RemovePaintingNode(1, 2, 0, true);
  EXPECT_TRUE(platform_ref->remove_ids_.empty());
  EXPECT_EQ(platform_ref->external_memory_report_request_count_, 0);

  manager->painting_context()->RemovePaintingNode(1, 3, 0, false);
  EXPECT_EQ(platform_ref->external_memory_report_request_count_, 0);
  manager->painting_context()->RemovePaintingNode(1, 4, 1, false);
  EXPECT_EQ(platform_ref->external_memory_report_request_count_, 0);

  manager->painting_context()->UpdateNodeReadyPatching();
  ASSERT_EQ(platform_ref->remove_ids_.size(), 2U);
  EXPECT_EQ(platform_ref->remove_ids_[0], 3);
  EXPECT_EQ(platform_ref->remove_ids_[1], 4);
  EXPECT_EQ(platform_ref->external_memory_report_request_count_, 1);
  EXPECT_EQ(platform_ref->external_memory_report_delay_ms_, 1000);

  manager->painting_context()->UpdateNodeReadyPatching();
  EXPECT_EQ(platform_ref->external_memory_report_request_count_, 1);
}

TEST_F(ElementManagerTest, FeatureOffDoesNotRequestExternalMemoryReport) {
  {
    ScopedExternalBoolEnv feature(
        LynxEnv::Key::ENABLE_FIBER_ELEMENT_MEMORY_REPORT, false);
    CreateManager();
  }
  auto* platform_ref = static_cast<MockPaintingContextPlatformRef*>(
      manager->painting_context()->impl()->GetPlatformRef().get());

  manager->painting_context()->RemovePaintingNode(1, 2, 0, false);
  manager->painting_context()->UpdateNodeReadyPatching();

  ASSERT_EQ(platform_ref->remove_ids_.size(), 1U);
  EXPECT_EQ(platform_ref->remove_ids_[0], 2);
  EXPECT_EQ(platform_ref->external_memory_report_request_count_, 0);
}

TEST_F(ElementManagerTest, CreateFiberComponent) {
  base::String component_id("21");
  int32_t css_id = 100;
  base::String entry_name("__Card__");
  base::String component_name("TestComp");
  base::String path("/index/components/TestComp");
  auto comp = manager->CreateFiberComponent(component_id, css_id, entry_name,
                                            component_name, path);

  EXPECT_EQ(comp->GetTag(), "component");
  EXPECT_TRUE(comp->is_component());
  EXPECT_EQ(comp->component_path().c_str(), path.c_str());
  EXPECT_EQ(manager->GetComponent(component_id.str()), comp.get());
}

TEST_F(ElementManagerTest, CreateFiberList) {
  lepus::Value component_at_index(10);
  lepus::Value enqueue_component;
  lepus::Value component_at_indexes;

  auto list = manager->CreateFiberList(nullptr, "list", component_at_index,
                                       enqueue_component, component_at_indexes);

  EXPECT_EQ(list->GetTag(), "list");
  EXPECT_TRUE(list->is_list());
}

TEST_F(ElementManagerTest, CreateFiberWrapperElement) {
  auto wrapper = manager->CreateFiberWrapperElement();

  EXPECT_EQ(wrapper->GetTag(), "wrapper");
  EXPECT_TRUE(wrapper->is_wrapper());
}

TEST_F(ElementManagerTest, ComponentManagerFiber) {
  base::String component_id("21");
  int32_t css_id = 100;
  base::String entry_name("__Card__");
  base::String component_name("TestComp");
  base::String path("/index/components/TestComp");

  EXPECT_EQ(manager->GetComponent(component_id.str()), nullptr);

  auto comp = manager->CreateFiberComponent(component_id, css_id, entry_name,
                                            component_name, path);
  EXPECT_EQ(manager->GetComponent(component_id.str()), comp.get());

  base::String component2_id("22");
  auto comp2 = manager->CreateFiberComponent(component2_id, css_id, entry_name,
                                             component_name, path);
  EXPECT_EQ(manager->GetComponent(component2_id.str()), comp2.get());

  // erase component
  comp = nullptr;
  EXPECT_EQ(manager->GetComponent(component_id.str()), nullptr);
  EXPECT_EQ(manager->GetComponent(component2_id.str()), comp2.get());

  // record component back
  comp = manager->CreateFiberComponent(component_id, css_id, entry_name,
                                       component_name, path);
  EXPECT_EQ(manager->GetComponent(component_id.str()), comp.get());

  // record another component with same id
  auto comp_copy = manager->CreateFiberComponent(
      component_id, css_id, entry_name, component_name, path);
  EXPECT_EQ(manager->GetComponent(component_id.str()), comp_copy.get());
}

TEST_F(ElementManagerTest, CreateFiberRawText) {
  auto raw_text = manager->CreateFiberRawText();

  EXPECT_EQ(raw_text->GetTag(), "raw-text");
  EXPECT_TRUE(raw_text->is_raw_text());
}

TEST_F(ElementManagerTest, IsTagVirtual) {
  EXPECT_EQ(manager->IsShadowNodeVirtual("view"), false);
  EXPECT_EQ(manager->IsShadowNodeVirtual("inline-text"), true);
  EXPECT_EQ(manager->IsShadowNodeVirtual("inline-image"), true);
  EXPECT_EQ(manager->IsShadowNodeVirtual("image"), false);
  EXPECT_EQ(manager->IsShadowNodeVirtual("text"), false);
}

TEST_F(ElementManagerTest, IsTagCustom) {
  EXPECT_EQ(static_cast<bool>(manager->GetNodeInfoByTag("view") &
                              LayoutNodeType::CUSTOM),
            false);
  EXPECT_EQ(static_cast<bool>(manager->GetNodeInfoByTag("inline-text") &
                              LayoutNodeType::CUSTOM),
            true);
  EXPECT_EQ(static_cast<bool>(manager->GetNodeInfoByTag("inline-image") &
                              LayoutNodeType::CUSTOM),
            true);
  EXPECT_EQ(static_cast<bool>(manager->GetNodeInfoByTag("image") &
                              LayoutNodeType::CUSTOM),
            false);
  EXPECT_EQ(static_cast<bool>(manager->GetNodeInfoByTag("text") &
                              LayoutNodeType::CUSTOM),
            true);
}

TEST_F(ElementManagerTest, CreateFiberElementView) {
  base::String tag("view");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_view());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_VIEW;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_view());
}

TEST_F(ElementManagerTest, CreateFiberElementText) {
  base::String tag("text");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_text());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_TEXT;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_text());
}

TEST_F(ElementManagerTest, CreateFiberElementRawText) {
  base::String tag("raw-text");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_raw_text());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_RAW_TEXT;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_raw_text());
}

TEST_F(ElementManagerTest, CreateFiberElementImage) {
  base::String tag("image");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_image());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_IMAGE;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_image());

  base::String raw_tag("custom-image");
  auto static_node =
      ElementManager::StaticCreateFiberElement(tag_enum, raw_tag);

  EXPECT_EQ(static_node->GetTag(), tag.str());

  EXPECT_TRUE(static_node->is_image());
}

TEST_F(ElementManagerTest, CreateFiberElementEcomImage) {
  base::String tag("ecom-image");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_image());

  node = manager->CreateFiberNode(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_image());

  auto static_node =
      ElementManager::StaticCreateFiberElement(ELEMENT_OTHER, tag);

  EXPECT_EQ(static_node->GetTag(), tag.str());

  EXPECT_TRUE(static_node->is_image());
}

TEST_F(ElementManagerTest, CreateFiberElementScrollView) {
  base::String tag("scroll-view");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_scroll_view());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_SCROLL_VIEW;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_scroll_view());
}

TEST_F(ElementManagerTest, CreateFiberElementList) {
  base::String tag("list");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_list());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_LIST;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_list());
}

TEST_F(ElementManagerTest, CreateFiberElementComponent) {
  base::String tag("component");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_component());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_COMPONENT;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_component());
}

TEST_F(ElementManagerTest, CreateFiberElementPage) {
  auto config = std::make_shared<PageConfig>();
  config->SetEnableFiberArch(true);
  manager->SetConfig(config);
  base::String tag("page");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_page());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_PAGE;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_page());
}

TEST_F(ElementManagerTest, CreateFiberElementNone) {
  base::String tag("none");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_TRUE(node->is_none());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_NONE;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_TRUE(node->is_none());
}

TEST_F(ElementManagerTest, CreateFiberElementWrapper) {
  base::String tag("wrapper");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_wrapper());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_WRAPPER;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_wrapper());
}

TEST_F(ElementManagerTest, CreateFiberElementXText) {
  base::String tag("x-text");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_text());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_X_TEXT;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_text());
}

TEST_F(ElementManagerTest, CreateFiberElementXScrollView) {
  base::String tag("x-scroll-view");
  auto node = manager->CreateFiberElement(tag);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_scroll_view());

  ElementBuiltInTagEnum tag_enum = ElementBuiltInTagEnum::ELEMENT_X_SCROLL_VIEW;
  node = manager->CreateFiberElement(tag_enum);

  EXPECT_EQ(node->GetTag(), tag.str());

  EXPECT_TRUE(node->is_scroll_view());
}

TEST_F(ElementManagerTest, ReloadTemplateEvent) {
  base::String tag("none");
  auto node = manager->CreateFiberElement(tag);
  node->CreateElementContainer(false);
  auto options = std::make_shared<PipelineOptions>();
  options->is_reload_template = true;
  auto config = std::make_shared<PageConfig>();
  config->SetEnableReloadLifecycle(true);
  manager->SetConfig(config);
  manager->OnPatchFinish(options, node.get());
  auto* mock_platform_ref = reinterpret_cast<MockPaintingContextPlatformRef*>(
      manager->painting_context()->impl()->GetPlatformRef().get());
  auto reload_ids = mock_platform_ref->reload_ids_;
  EXPECT_EQ(reload_ids.size(), 1);
  EXPECT_EQ(reload_ids.front(), node->impl_id());

  mock_platform_ref->reload_ids_.clear();
  config->SetEnableReloadLifecycle(false);
  manager->OnPatchFinish(options, node.get());
  reload_ids = mock_platform_ref->reload_ids_;
  EXPECT_EQ(reload_ids.size(), 0);
}

// Mock SharedCSSFragmentWrapper for testing adopted stylesheets
class MockSharedCSSFragmentWrapper : public tasm::SharedCSSFragmentWrapper {
 public:
  MockSharedCSSFragmentWrapper() : SharedCSSFragmentWrapper(nullptr) {}

  // Simple mock fragment pointer accessible for tests
  std::unique_ptr<tasm::SharedCSSFragment> fragment_;
};

TEST_F(ElementManagerTest, AdoptStyleSheet_Basic) {
  // Create a mock wrapper
  auto wrapper = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());

  // Initially no adopted stylesheets
  EXPECT_TRUE(manager->GetAdoptedStyleSheets().empty());

  // Adopt the stylesheet
  manager->AdoptStyleSheet(wrapper);

  // Verify it was added
  const auto& adopted_sheets = manager->GetAdoptedStyleSheets();
  EXPECT_EQ(adopted_sheets.size(), 1);
  EXPECT_EQ(adopted_sheets[0].get(), wrapper.get());
}

TEST_F(ElementManagerTest, AdoptStyleSheet_Multiple) {
  // Create multiple mock wrappers
  auto wrapper1 = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());
  auto wrapper2 = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());
  auto wrapper3 = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());

  // Adopt multiple stylesheets
  manager->AdoptStyleSheet(wrapper1);
  manager->AdoptStyleSheet(wrapper2);
  manager->AdoptStyleSheet(wrapper3);

  // Verify all were added in order
  const auto& adopted_sheets = manager->GetAdoptedStyleSheets();
  EXPECT_EQ(adopted_sheets.size(), 3);
  EXPECT_EQ(adopted_sheets[0].get(), wrapper1.get());
  EXPECT_EQ(adopted_sheets[1].get(), wrapper2.get());
  EXPECT_EQ(adopted_sheets[2].get(), wrapper3.get());
}

TEST_F(ElementManagerTest, ClearAdoptedStyleSheets) {
  // Create and adopt a stylesheet
  auto wrapper = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());
  manager->AdoptStyleSheet(wrapper);

  // Verify it was added
  EXPECT_EQ(manager->GetAdoptedStyleSheets().size(), 1);

  // Clear adopted stylesheets
  manager->ClearAdoptedStyleSheets();

  // Verify list is empty
  EXPECT_TRUE(manager->GetAdoptedStyleSheets().empty());

  // Can adopt again after clearing
  manager->AdoptStyleSheet(wrapper);
  EXPECT_EQ(manager->GetAdoptedStyleSheets().size(), 1);
}

TEST_F(ElementManagerTest, AdoptStyleSheet_NullWrapper) {
  // Test adopting null wrapper (should not crash)
  manager->AdoptStyleSheet(fml::RefPtr<MockSharedCSSFragmentWrapper>());

  // List should still be valid (may contain null or be empty depending on
  // implementation) The important thing is it doesn't crash
  SUCCEED();
}

TEST_F(ElementManagerTest, GetAdoptedStyleSheets_ThreadSafeCopy) {
  auto wrapper = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());
  manager->AdoptStyleSheet(wrapper);

  const auto sheets1 = manager->GetAdoptedStyleSheets();
  const auto sheets2 = manager->GetAdoptedStyleSheets();

  // GetAdoptedStyleSheets returns a copy under the shared lock for thread
  // safety, so each call produces a distinct vector object.
  EXPECT_NE(&sheets1, &sheets2);
  EXPECT_EQ(sheets1.size(), sheets2.size());
  EXPECT_EQ(sheets1.size(), 1u);
}

TEST_F(ElementManagerTest, AdoptedStylesheets_IntegrationWithFiberElement) {
  auto config = std::make_shared<PageConfig>();
  config->SetEnableFiberArch(true);
  manager->SetConfig(config);

  base::String component_id("test-component");
  int32_t css_id = 100;
  auto root = manager->CreateFiberPage(component_id, css_id);

  auto wrapper = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());
  manager->AdoptStyleSheet(wrapper);

  EXPECT_EQ(manager->GetAdoptedStyleSheets().size(), 1);

  const auto& adopted_sheets = manager->GetAdoptedStyleSheets();
  EXPECT_FALSE(adopted_sheets.empty());

  manager->ClearAdoptedStyleSheets();
  EXPECT_TRUE(manager->GetAdoptedStyleSheets().empty());
}

TEST_F(ElementManagerTest, AdoptedStylesheets_MultipleAdoption) {
  auto wrapper1 = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());
  auto wrapper2 = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());
  auto wrapper3 = fml::AdoptRef<MockSharedCSSFragmentWrapper>(
      new MockSharedCSSFragmentWrapper());

  manager->AdoptStyleSheet(wrapper1);
  manager->AdoptStyleSheet(wrapper2);
  manager->AdoptStyleSheet(wrapper3);

  EXPECT_EQ(manager->GetAdoptedStyleSheets().size(), 3);

  manager->ClearAdoptedStyleSheets();
  EXPECT_TRUE(manager->GetAdoptedStyleSheets().empty());

  manager->AdoptStyleSheet(wrapper1);
  EXPECT_EQ(manager->GetAdoptedStyleSheets().size(), 1);
}

TEST_F(ElementManagerTest, EnableAnimationForwardUpdatePreservation_Default) {
  // Default value should be false (initialized in header)
  EXPECT_FALSE(manager->EnableAnimationForwardUpdatePreservation());
}

TEST_F(ElementManagerTest, EnableAnimationForwardUpdatePreservation_True) {
  // Set config with TRUE_VALUE
  auto config = std::make_shared<PageConfig>();
  config->enable_animation_forward_update_preservation_ = true;
  manager->SetConfig(config);
  EXPECT_TRUE(manager->EnableAnimationForwardUpdatePreservation());
}

TEST_F(ElementManagerTest, EnableAnimationForwardUpdatePreservation_False) {
  // Set config with FALSE_VALUE
  auto config = std::make_shared<PageConfig>();
  config->enable_animation_forward_update_preservation_ = false;
  manager->SetConfig(config);
  EXPECT_FALSE(manager->EnableAnimationForwardUpdatePreservation());
}

TEST_F(ElementManagerTest,
       LayoutUIOperationOverlapRequiresLayoutAndFragmentModes) {
  manager->page_options_.SetEmbeddedMode(EmbeddedMode::LAYOUT_IN_ELEMENT);
  EXPECT_FALSE(manager->IsLayoutUIOperationOverlapModeOn());

  manager->page_options_.SetEmbeddedMode(EmbeddedMode::FRAGMENT_LAYER_RENDER);
  EXPECT_FALSE(manager->IsLayoutUIOperationOverlapModeOn());

  manager->page_options_.SetEmbeddedMode(static_cast<EmbeddedMode>(
      static_cast<int32_t>(EmbeddedMode::LAYOUT_IN_ELEMENT) |
      static_cast<int32_t>(EmbeddedMode::FRAGMENT_LAYER_RENDER)));
  EXPECT_TRUE(manager->IsLayoutUIOperationOverlapModeOn());

  manager->page_options_.SetEmbeddedMode(static_cast<EmbeddedMode>(
      static_cast<int32_t>(EmbeddedMode::LAYOUT_IN_ELEMENT) |
      static_cast<int32_t>(EmbeddedMode::FRAGMENT_LAYER_RENDER) |
      static_cast<int32_t>(EmbeddedMode::USE_TEXT_SERVICE)));
  EXPECT_TRUE(manager->IsLayoutUIOperationOverlapModeOn());
}

TEST_F(ElementManagerTest, LayoutUIOperationOverlapThreadStrategies) {
  manager->SetThreadStrategy(base::ThreadStrategyForRendering::ALL_ON_UI);
  EXPECT_TRUE(manager->ShouldRunLayoutConcurrentWithUIOperations());

  manager->SetThreadStrategy(base::ThreadStrategyForRendering::PART_ON_LAYOUT);
  EXPECT_TRUE(manager->ShouldRunLayoutConcurrentWithUIOperations());

  manager->SetThreadStrategy(base::ThreadStrategyForRendering::MOST_ON_TASM);
  EXPECT_FALSE(manager->ShouldRunLayoutConcurrentWithUIOperations());

  manager->SetThreadStrategy(base::ThreadStrategyForRendering::MULTI_THREADS);
  EXPECT_FALSE(manager->ShouldRunLayoutConcurrentWithUIOperations());
}

TEST_P(ElementManagerUIOperationOverlapTest,
       PendingQueueUsesExpectedLayoutOrchestration) {
  const auto& param = GetParam();
  ConfigureManager(param);
  auto recorder = InstallRecorder(param.expect_concurrent_layout);
  painting_context->on_create_platform_renderer_ = [recorder]() {
    recorder->OnUIOperation();
  };
  auto queue = SetUIOperationQueue(param);
  CreateAndFlushPage();
  ASSERT_GT(painting_context->create_platform_renderer_enqueue_count_.load(),
            0u);
  ASSERT_EQ(painting_context->create_platform_renderer_execute_count_.load(),
            0u);
  ASSERT_TRUE(queue->HasPendingOperations());
  const auto request_layout_thread = std::this_thread::get_id();

  auto options = std::make_shared<PipelineOptions>();
  manager->RequestLayout(options);

  EXPECT_TRUE(options->has_layout);
  ASSERT_TRUE(recorder->WaitForUIOperation());
  EXPECT_EQ(painting_context->create_platform_renderer_enqueue_count_.load(),
            painting_context->create_platform_renderer_execute_count_.load());
  const auto events = recorder->Events();
  ASSERT_GE(events.size(), 3u);

  if (param.expect_concurrent_layout) {
    EXPECT_TRUE(recorder->UIOperationObservedLayout());
    EXPECT_FALSE(recorder->UIOperationWaitTimedOut());
    EXPECT_FALSE(recorder->LayoutWaitTimedOut());
    EXPECT_TRUE(recorder->LayoutOnConcurrentLoop());
    EXPECT_NE(recorder->LayoutThread(), request_layout_thread);
    EXPECT_EQ(recorder->UIOperationThread(), request_layout_thread);
    EXPECT_NE(recorder->UIOperationThread(), recorder->LayoutThread());
  } else {
    const auto flush = std::find(events.begin(), events.end(),
                                 LayoutOrchestrationEvent::kFlush);
    const auto layout = std::find(events.begin(), events.end(),
                                  LayoutOrchestrationEvent::kLayout);
    ASSERT_NE(flush, events.end());
    ASSERT_NE(layout, events.end());
    EXPECT_LT(flush, layout);
    EXPECT_FALSE(recorder->LayoutOnConcurrentLoop());
    EXPECT_EQ(recorder->LayoutThread(), request_layout_thread);
    EXPECT_NE(recorder->UIOperationThread(), request_layout_thread);
  }
}

TEST_P(ElementManagerUIOperationOverlapTest,
       EmptyQueueKeepsLayoutOnCurrentThread) {
  const auto& param = GetParam();
  ConfigureManager(param);
  CreateAndFlushPage();
  auto queue = SetUIOperationQueue(param);
  ASSERT_FALSE(queue->HasPendingOperations());
  auto recorder = InstallRecorder(false);
  const auto request_layout_thread = std::this_thread::get_id();

  auto options = std::make_shared<PipelineOptions>();
  manager->RequestLayout(options);

  EXPECT_TRUE(options->has_layout);
  const auto events = recorder->Events();
  ASSERT_GE(events.size(), 2u);
  EXPECT_EQ(events[0], LayoutOrchestrationEvent::kLayout);
  EXPECT_EQ(events[1], LayoutOrchestrationEvent::kFlush);
  EXPECT_FALSE(recorder->LayoutOnConcurrentLoop());
  EXPECT_EQ(recorder->LayoutThread(), request_layout_thread);
}

TEST_P(ElementManagerUIOperationOverlapTest,
       PreservesFallbackCreateOperationUntilViewportReadyLayout) {
  const auto& param = GetParam();
  ConfigureManager(param);
  auto queue = SetUIOperationQueue(param);
  auto page = manager->CreateFiberPage("page", 11);
  auto fallback_ui = manager->CreateFiberElement("x-custom");
  page->InsertNode(fallback_ui);
  page->FlushActionsAsRoot();
  ASSERT_GT(
      painting_context->create_platform_extended_renderer_enqueue_count_.load(),
      0u);
  ASSERT_EQ(painting_context->create_platform_renderer_execute_count_.load(),
            0u);
  ASSERT_TRUE(queue->HasPendingOperations());

  auto pre_viewport_options = std::make_shared<PipelineOptions>();
  manager->RequestLayout(pre_viewport_options);

  EXPECT_FALSE(pre_viewport_options->has_layout);
  EXPECT_EQ(painting_context->create_platform_renderer_execute_count_.load(),
            0u);
  ASSERT_TRUE(queue->HasPendingOperations());

  auto recorder = InstallRecorder(param.expect_concurrent_layout);
  painting_context->on_create_platform_renderer_ = [recorder]() {
    recorder->OnUIOperation();
  };
  manager->has_viewport_ready_ = true;
  const auto request_layout_thread = std::this_thread::get_id();

  auto options = std::make_shared<PipelineOptions>();
  manager->RequestLayout(options);

  EXPECT_TRUE(options->has_layout);
  ASSERT_TRUE(recorder->WaitForUIOperation());
  EXPECT_FALSE(queue->HasPendingOperations());
  EXPECT_EQ(painting_context->create_platform_renderer_enqueue_count_.load(),
            painting_context->create_platform_renderer_execute_count_.load());
  if (param.expect_concurrent_layout) {
    EXPECT_TRUE(recorder->UIOperationObservedLayout());
    EXPECT_FALSE(recorder->UIOperationWaitTimedOut());
    EXPECT_FALSE(recorder->LayoutWaitTimedOut());
    EXPECT_TRUE(recorder->LayoutOnConcurrentLoop());
    EXPECT_NE(recorder->LayoutThread(), request_layout_thread);
    EXPECT_EQ(recorder->UIOperationThread(), request_layout_thread);
    EXPECT_NE(recorder->UIOperationThread(), recorder->LayoutThread());
  } else {
    const auto events = recorder->Events();
    const auto flush = std::find(events.begin(), events.end(),
                                 LayoutOrchestrationEvent::kFlush);
    const auto layout = std::find(events.begin(), events.end(),
                                  LayoutOrchestrationEvent::kLayout);
    ASSERT_NE(flush, events.end());
    ASSERT_NE(layout, events.end());
    EXPECT_LT(flush, layout);
    EXPECT_FALSE(recorder->LayoutOnConcurrentLoop());
    EXPECT_EQ(recorder->LayoutThread(), request_layout_thread);
    EXPECT_NE(recorder->UIOperationThread(), request_layout_thread);
  }
}

INSTANTIATE_TEST_SUITE_P(
    Mode12And28, ElementManagerUIOperationOverlapTest,
    ::testing::Values(
        LayoutUIOperationOverlapParam{
            kLayoutFragmentMode, base::ThreadStrategyForRendering::ALL_ON_UI,
            true},
        LayoutUIOperationOverlapParam{
            kLayoutFragmentMode,
            base::ThreadStrategyForRendering::PART_ON_LAYOUT, true},
        LayoutUIOperationOverlapParam{
            kLayoutFragmentMode, base::ThreadStrategyForRendering::MOST_ON_TASM,
            false},
        LayoutUIOperationOverlapParam{
            kLayoutFragmentMode,
            base::ThreadStrategyForRendering::MULTI_THREADS, false},
        LayoutUIOperationOverlapParam{
            kLayoutFragmentTextMode,
            base::ThreadStrategyForRendering::ALL_ON_UI, true},
        LayoutUIOperationOverlapParam{
            kLayoutFragmentTextMode,
            base::ThreadStrategyForRendering::PART_ON_LAYOUT, true},
        LayoutUIOperationOverlapParam{
            kLayoutFragmentTextMode,
            base::ThreadStrategyForRendering::MOST_ON_TASM, false},
        LayoutUIOperationOverlapParam{
            kLayoutFragmentTextMode,
            base::ThreadStrategyForRendering::MULTI_THREADS, false}),
    LayoutUIOperationOverlapParamName);

TEST_F(ElementManagerTest,
       IntrinsicFontFacesResolvedOnceAcrossDecoratorsInSameView) {
  CSSFontFaceRuleMap fontfaces;
  auto font_rule = std::make_shared<CSSFontFaceRule>(
      "custom-font", CSSFontFaceAttrsMap{{"src", "url(custom.woff2)"}});
  fontfaces["custom-font"].push_back(font_rule);

  SharedCSSFragment shared(1, std::vector<int32_t>{}, CSSParserTokenMap{},
                           CSSKeyframesTokenMap{}, std::move(fontfaces));

  // Two decorators in the same LynxView sharing the same intrinsic fragment.
  CSSFragmentDecorator decorator_a(&shared, manager.get());
  CSSFragmentDecorator decorator_b(&shared, manager.get());

  size_t visit_count_a = 0;
  decorator_a.ForEachUnresolvedFontFaceMap(
      [](const CSSFontFaceRuleMap& map, void* cb_data) {
        if (!map.empty()) {
          ++*static_cast<size_t*>(cb_data);
        }
      },
      &visit_count_a);
  EXPECT_EQ(visit_count_a, 1u);

  // Mark the first decorator resolved; this should also register the shared
  // intrinsic fragment in the ElementManager so the second decorator skips it.
  decorator_a.MarkFontFacesResolved(true);

  size_t visit_count_b = 0;
  decorator_b.ForEachUnresolvedFontFaceMap(
      [](const CSSFontFaceRuleMap& map, void* cb_data) {
        if (!map.empty()) {
          ++*static_cast<size_t*>(cb_data);
        }
      },
      &visit_count_b);
  EXPECT_EQ(visit_count_b, 0u);

  // The shared intrinsic fragment itself must remain unmarked; only the
  // per-LynxView ElementManager tracks the resolved state.
  EXPECT_FALSE(shared.HasFontFacesResolved());
}

}  // namespace testing
}  // namespace tasm
}  // namespace lynx
