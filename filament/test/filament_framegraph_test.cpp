/*
 * Copyright (C) 2019 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "TextureCache.h"

#include "details/Texture.h"

#include "fg/details/DependencyGraph.h"
#include "fg/FrameGraph.h"
#include "fg/FrameGraphId.h"
#include "fg/FrameGraphResources.h"
#include "fg/FrameGraphTexture.h"

#include <private/backend/CircularBuffer.h>
#include <private/backend/CommandStream.h>
#include <private/backend/PlatformFactory.h>

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/Platform.h>

#include <utils/Logger.h>
#include <utils/StaticString.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>

using namespace filament;
using namespace backend;

class MockResourceAllocator final : public TextureCacheInterface {
    uint32_t handle = 0;
    struct MockDisposer final : public TextureCacheDisposerInterface {
        void destroy(TextureHandle) noexcept override {}
        void removeTextureCache(TextureCacheInterface*) noexcept override {}
    } disposer;

public:
    RenderTargetHandle createRenderTarget(utils::StaticString name,
            TargetBufferFlags targetBufferFlags,
            uint32_t width,
            uint32_t height,
            uint8_t samples,
            uint8_t layerCount,
            MRT color,
            TargetBufferInfo depth,
            TargetBufferInfo stencil) noexcept override {
        return RenderTargetHandle(++handle);
    }

    void destroyRenderTarget(RenderTargetHandle h) noexcept override {
    }

    std::unordered_map<std::string, TextureUsage> createdUsages;

    TextureHandle createTexture(utils::StaticString name, SamplerType target,
            uint8_t levels,
            TextureFormat format, uint8_t samples, uint32_t width, uint32_t height,
            uint32_t depth, std::array<TextureSwizzle, 4>,
            TextureUsage usage) noexcept override {
        createdUsages[name.c_str()] = usage;
        return TextureHandle(++handle);
    }

    void destroyTexture(TextureHandle h) noexcept override {
    }
};

class FrameGraphTest : public testing::Test {
protected:
    void SetUp() override {
    }

    void TearDown() override {
        //utils::io::sstream graphviz;
        //fg.export_graphviz(graphviz);
        //DLOG(INFO) << graphviz.c_str();

        PlatformFactory::destroy(&platform);
    }

    Backend backend = Backend::NOOP;
    CircularBuffer buffer = CircularBuffer{ 8192 };
    Platform* platform = PlatformFactory::create(&backend);
    CommandStream driverApi = CommandStream{ *platform->createDriver(nullptr, {}), buffer };
    MockResourceAllocator resourceAllocator;
    LinearAllocatorArena arena{"FrameGraph Test Arena", 1024 * 1024};
    FrameGraph fg{arena, 1024 * 1024, resourceAllocator};
};

class DependencyGraphTest : public testing::Test {
protected:
    void SetUp() override {
    }

    void TearDown() override {
    }

    LinearAllocatorArena rootArena{"DependencyGraphTest Root Arena", 64 * 1024};
    FrameGraphAllocator arena{"DependencyGraphTest Arena", {rootArena, 64 * 1024}};
};

class Node final : public DependencyGraph::Node {
    const char *mName;
    char const* getName() const noexcept override { return mName; }
public:
    Node(DependencyGraph& graph, const char* name) noexcept : DependencyGraph::Node(graph), mName(name) { }
};

TEST_F(DependencyGraphTest, Simple) {
    DependencyGraph graph(arena);
    Node* n0 = new Node(graph, "node 0");
    Node* n1 = new Node(graph, "node 1");
    Node* n2 = new Node(graph, "node 2");

    new DependencyGraph::Edge(graph, n0, n1);
    new DependencyGraph::Edge(graph, n1, n2);
    n2->makeTarget();

    graph.cull(arena);

    //utils::io::sstream graphviz;
    //graph.export_graphviz(graphviz);
    //DLOG(INFO) << graphviz.c_str();

    EXPECT_FALSE(n2->isCulled());
    EXPECT_FALSE(n1->isCulled());
    EXPECT_FALSE(n0->isCulled());

    EXPECT_EQ(n0->getRefCount(), 1);
    EXPECT_EQ(n1->getRefCount(), 1);
    EXPECT_EQ(n2->getRefCount(), 1);

    auto edges = graph.getEdges();
    auto nodes = graph.getNodes();
    graph.clear();
    for (auto const e : edges) { delete e; }
    for (auto const n : nodes) { delete n; }
}

TEST_F(DependencyGraphTest, Culling1) {
    DependencyGraph graph(arena);
    Node* n0 = new Node(graph, "node 0");
    Node* n1 = new Node(graph, "node 1");
    Node* n2 = new Node(graph, "node 2");
    Node* n1_0 = new Node(graph, "node 1.0");

    new DependencyGraph::Edge(graph, n0, n1);
    new DependencyGraph::Edge(graph, n1, n2);
    new DependencyGraph::Edge(graph, n1, n1_0);
    n2->makeTarget();

    graph.cull(arena);

    //utils::io::sstream graphviz;
    //graph.export_graphviz(graphviz);
    //DLOG(INFO) << graphviz.c_str();

    EXPECT_TRUE(n1_0->isCulled());

    EXPECT_FALSE(n2->isCulled());
    EXPECT_FALSE(n1->isCulled());
    EXPECT_FALSE(n0->isCulled());

    EXPECT_EQ(n0->getRefCount(), 1);
    EXPECT_EQ(n1->getRefCount(), 1);
    EXPECT_EQ(n2->getRefCount(), 1);
    EXPECT_EQ(n1_0->getRefCount(), 0);

    auto edges = graph.getEdges();
    auto nodes = graph.getNodes();
    graph.clear();
    for (auto const e : edges) { delete e; }
    for (auto const n : nodes) { delete n; }
}

TEST_F(DependencyGraphTest, Culling2) {
    DependencyGraph graph(arena);
    Node* n0 = new Node(graph, "node 0");
    Node* n1 = new Node(graph, "node 1");
    Node* n2 = new Node(graph, "node 2");
    Node* n1_0 = new Node(graph, "node 1.0");
    Node* n1_0_0 = new Node(graph, "node 1.0.0");
    Node* n1_0_1 = new Node(graph, "node 1.0.1");

    new DependencyGraph::Edge(graph, n0, n1);
    new DependencyGraph::Edge(graph, n1, n2);
    new DependencyGraph::Edge(graph, n1, n1_0);
    new DependencyGraph::Edge(graph, n1_0, n1_0_0);
    new DependencyGraph::Edge(graph, n1_0, n1_0_1);
    n2->makeTarget();

    graph.cull(arena);

    //utils::io::sstream graphviz;
    //graph.export_graphviz(graphviz);
    //DLOG(INFO) << graphviz.c_str();

    EXPECT_TRUE(n1_0->isCulled());
    EXPECT_TRUE(n1_0_0->isCulled());
    EXPECT_TRUE(n1_0_1->isCulled());

    EXPECT_FALSE(n2->isCulled());
    EXPECT_FALSE(n1->isCulled());
    EXPECT_FALSE(n0->isCulled());

    EXPECT_EQ(n0->getRefCount(), 1);
    EXPECT_EQ(n1->getRefCount(), 1);
    EXPECT_EQ(n2->getRefCount(), 1);
    EXPECT_EQ(n1_0->getRefCount(), 0);
    EXPECT_EQ(n1_0_0->getRefCount(), 0);
    EXPECT_EQ(n1_0_1->getRefCount(), 0);

    auto edges = graph.getEdges();
    auto nodes = graph.getNodes();
    graph.clear();
    for (auto e : edges) { delete e; }
    for (auto n : nodes) { delete n; }
}

TEST_F(FrameGraphTest, ReadRead) {
    struct PassData {
        FrameGraphId<FrameGraphTexture> input;
    };
    bool executed = false;
    auto const& pass = fg.addPass<PassData>("Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.create<FrameGraphTexture>("Input buffer", {.width=16, .height=32});
                data.input = builder.read(data.input, FrameGraphTexture::Usage::SAMPLEABLE);
                data.input = builder.read(data.input, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.sideEffect();
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                executed = true;
                EXPECT_EQ(resources.getUsage(data.input), FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);
            });

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    EXPECT_FALSE(fg.isCulled(pass));

    fg.execute(driverApi);
    EXPECT_TRUE(executed);
}

TEST_F(FrameGraphTest, WriteWrite) {
    struct PassData {
        FrameGraphId<FrameGraphTexture> output1;
        FrameGraphId<FrameGraphTexture> output2;
    };
    bool executed = false;
    auto const& pass = fg.addPass<PassData>("Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.output1 = builder.create<FrameGraphTexture>("Input buffer", {.width=16, .height=32});
                data.output1 = builder.write(data.output1, FrameGraphTexture::Usage::UPLOADABLE);
                data.output2 = builder.write(data.output1, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                EXPECT_EQ(data.output1, data.output2);
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                executed = true;
                EXPECT_EQ(resources.getUsage(data.output2), FrameGraphTexture::Usage::UPLOADABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);
            });

    fg.present(pass->output2);

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    EXPECT_FALSE(fg.isCulled(pass));

    fg.execute(driverApi);
    EXPECT_TRUE(executed);
}

TEST_F(FrameGraphTest, WriteRead) {
    struct PassData {
        FrameGraphId<FrameGraphTexture> inout;
    };
    auto const& pass = fg.addPass<PassData>("Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.inout = builder.create<FrameGraphTexture>("Inout buffer", {.width=16, .height=32});
                data.inout = builder.write(data.inout);
                EXPECT_ANY_THROW( builder.read(data.inout) );
            },
            [=](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                FAIL() << "Culled pass should not be executed";
            });

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    EXPECT_TRUE(fg.isCulled(pass));

    fg.execute(driverApi);
}

TEST_F(FrameGraphTest, ReadWrite) {
    FrameGraphTexture const inputTexture{ .handle = Handle<HwTexture>{ 0x3141 }};
    FrameGraphId<FrameGraphTexture> const imported = fg.import("Imported input texture",
            FrameGraphTexture::Descriptor{ .width = 640, .height = 400 },
            FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT,
            inputTexture);

    struct PassData {
        FrameGraphId<FrameGraphTexture> inout;
        FrameGraphId<FrameGraphTexture> imported;
    };
    bool executed = false;
    auto const& pass = fg.addPass<PassData>("Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.inout = builder.create<FrameGraphTexture>("Inout buffer", {.width=16, .height=32});
                data.inout = builder.read(data.inout);
                data.inout = builder.write(data.inout);
                data.imported = builder.read(imported, FrameGraphTexture::Usage::SAMPLEABLE);
                data.imported = builder.write(data.imported, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                executed = true;
                EXPECT_EQ(resources.getUsage(data.inout), FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                EXPECT_EQ(resources.getUsage(data.imported), FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);
            });

    fg.present(pass->inout);

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    EXPECT_FALSE(fg.isCulled(pass));

    fg.execute(driverApi);
    EXPECT_TRUE(executed);
}

TEST_F(FrameGraphTest, Culling1) {
    struct PassData {
        FrameGraphId<FrameGraphTexture> out0;
        FrameGraphId<FrameGraphTexture> out1;
    };
    bool executed = false;
    auto const& pass = fg.addPass<PassData>("Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.out0 = builder.create<FrameGraphTexture>("Out0 buffer", {.width=16, .height=32});
                data.out0 = builder.write(data.out0, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                data.out1 = builder.create<FrameGraphTexture>("Out1 buffer", {.width=16, .height=32});
                data.out1 = builder.write(data.out1, FrameGraphTexture::Usage::UPLOADABLE);
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                executed = true;
                // even if out1 is not consumed, we expect it to exist, because this pass needs it
                EXPECT_TRUE(resources.get(data.out0).handle);
                EXPECT_TRUE(resources.get(data.out1).handle);
                EXPECT_EQ(resources.getUsage(data.out0), FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                EXPECT_EQ(resources.getUsage(data.out1), FrameGraphTexture::Usage::UPLOADABLE);
            });

    fg.present(pass->out0);

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    EXPECT_FALSE(fg.isCulled(pass));

    fg.execute(driverApi);
    EXPECT_TRUE(executed);
}

TEST_F(FrameGraphTest, Basic) {
    int depthPassExecuted = 0;
    int gBufferPassExecuted = 0;
    int lightingPassExecuted = 0;
    int postPassExecuted = 0;

    struct DepthPassData {
        FrameGraphId<FrameGraphTexture> depth;
    };
    auto const& depthPass = fg.addPass<DepthPassData>("Depth pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.depth = builder.create<FrameGraphTexture>("Depth Buffer", {.width=16, .height=32});
                data.depth = builder.write(data.depth, FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                builder.declareRenderPass("Depth target", { .attachments = { .depth = data.depth }});
                EXPECT_TRUE(fg.isValid(data.depth));
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                depthPassExecuted++;
                FrameGraphTexture const& depth = resources.get(data.depth);
                EXPECT_TRUE((bool)depth.handle);
                auto const rp = resources.getRenderPassInfo();
                EXPECT_EQ(rp.params.flags.discardStart, TargetBufferFlags::DEPTH);
                EXPECT_EQ(rp.params.flags.discardEnd, TargetBufferFlags::NONE);
                EXPECT_EQ(rp.params.viewport.width, 16);
                EXPECT_EQ(rp.params.viewport.height, 32);
                EXPECT_TRUE((bool)rp.target);
            });

    struct GBufferPassData {
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> gbuf1;
        FrameGraphId<FrameGraphTexture> gbuf2;
        FrameGraphId<FrameGraphTexture> gbuf3;
    };
    auto const& gBufferPass = fg.addPass<GBufferPassData>("Gbuffer pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.depth = builder.read(depthPass->depth, FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                FrameGraphTexture::Descriptor const desc = builder.getDescriptor(data.depth);
                data.gbuf1 = builder.create<FrameGraphTexture>("Gbuffer 1", desc);
                data.gbuf2 = builder.create<FrameGraphTexture>("Gbuffer 2", desc);
                data.gbuf3 = builder.create<FrameGraphTexture>("Gbuffer 3", desc);
                data.depth = builder.write(data.depth, FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                data.gbuf1 = builder.write(data.gbuf1, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                data.gbuf2 = builder.write(data.gbuf2, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                data.gbuf3 = builder.write(data.gbuf3, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.declareRenderPass("Gbuffer target", { .attachments = {
                        .color = { data.gbuf1, data.gbuf2, data.gbuf3 },
                        .depth = data.depth
                }});

                EXPECT_TRUE(fg.isValid(data.depth));
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi&) {
                gBufferPassExecuted++;
                FrameGraphTexture const& depth = resources.get(data.depth);
                FrameGraphTexture const& gbuf1 = resources.get(data.gbuf1);
                FrameGraphTexture const& gbuf2 = resources.get(data.gbuf2);
                FrameGraphTexture const& gbuf3 = resources.get(data.gbuf3);
                EXPECT_TRUE(bool(depth.handle));
                EXPECT_TRUE(bool(gbuf1.handle));
                EXPECT_TRUE(bool(gbuf2.handle));
                EXPECT_TRUE(bool(gbuf3.handle));
                auto rp = resources.getRenderPassInfo();
                EXPECT_EQ(rp.params.flags.discardStart,
                        TargetBufferFlags::COLOR0
                        | TargetBufferFlags::COLOR1
                        | TargetBufferFlags::COLOR2);
                EXPECT_EQ(rp.params.flags.discardEnd, TargetBufferFlags::COLOR0);
                EXPECT_EQ(rp.params.viewport.width, 16);
                EXPECT_EQ(rp.params.viewport.height, 32);
                EXPECT_TRUE(bool(rp.target));
            });

    struct LightingPassData {
        FrameGraphId<FrameGraphTexture> lightingBuffer;
        FrameGraphId<FrameGraphTexture> depth;
        FrameGraphId<FrameGraphTexture> gbuf1;
        FrameGraphId<FrameGraphTexture> gbuf2;
        FrameGraphId<FrameGraphTexture> gbuf3;
    };
    auto const& lightingPass = fg.addPass<LightingPassData>("Lighting pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.depth = builder.read(gBufferPass->depth, FrameGraphTexture::Usage::SAMPLEABLE);
                data.gbuf1 = gBufferPass->gbuf1;
                data.gbuf2 = builder.read(gBufferPass->gbuf2, FrameGraphTexture::Usage::SAMPLEABLE);
                data.gbuf3 = builder.read(gBufferPass->gbuf3, FrameGraphTexture::Usage::SAMPLEABLE);
                FrameGraphTexture::Descriptor const desc = builder.getDescriptor(data.depth);
                data.lightingBuffer = builder.create<FrameGraphTexture>("Lighting buffer", desc);
                data.lightingBuffer = builder.declareRenderPass(data.lightingBuffer);
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                lightingPassExecuted++;
                FrameGraphTexture const& lightingBuffer = resources.get(data.lightingBuffer);
                FrameGraphTexture const& depth = resources.get(data.depth);
                EXPECT_ANY_THROW(FrameGraphTexture const& gbuf1 = resources.get(data.gbuf1));
                FrameGraphTexture const& gbuf2 = resources.get(data.gbuf2);
                FrameGraphTexture const& gbuf3 = resources.get(data.gbuf3);
                EXPECT_TRUE((bool)lightingBuffer.handle);
                EXPECT_TRUE((bool)depth.handle);
                EXPECT_TRUE((bool)gbuf2.handle);
                EXPECT_TRUE((bool)gbuf3.handle);
                auto rp = resources.getRenderPassInfo();
                EXPECT_EQ(rp.params.flags.discardStart,TargetBufferFlags::COLOR0);
                EXPECT_EQ(rp.params.flags.discardEnd, TargetBufferFlags::NONE);
                EXPECT_EQ(rp.params.viewport.width, 16);
                EXPECT_EQ(rp.params.viewport.height, 32);
                EXPECT_TRUE((bool)rp.target);
            });

    struct DebugPass {
        FrameGraphId<FrameGraphTexture> debugBuffer;
        FrameGraphId<FrameGraphTexture> gbuf1;
        FrameGraphId<FrameGraphTexture> gbuf2;
        FrameGraphId<FrameGraphTexture> gbuf3;
    };
    auto const& culledPass = fg.addPass<DebugPass>("DebugPass pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.gbuf1 = builder.read(lightingPass->gbuf1, FrameGraphTexture::Usage::SAMPLEABLE);
                data.gbuf2 = builder.read(lightingPass->gbuf2, FrameGraphTexture::Usage::SAMPLEABLE);
                data.gbuf3 = builder.read(lightingPass->gbuf3, FrameGraphTexture::Usage::SAMPLEABLE);
                FrameGraphTexture::Descriptor const desc = builder.getDescriptor(data.gbuf1);
                data.debugBuffer = builder.create<FrameGraphTexture>("Debug buffer", desc);
                data.debugBuffer = builder.declareRenderPass(data.debugBuffer);
            },
            [=](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                FAIL() << "Culled pass should not be executed";
            });

    struct PostPassData {
        FrameGraphId<FrameGraphTexture> lightingBuffer;
        FrameGraphId<FrameGraphTexture> backBuffer;
        struct {
            FrameGraphId<FrameGraphTexture> depth;
            FrameGraphId<FrameGraphTexture> gbuf1;
            FrameGraphId<FrameGraphTexture> gbuf2;
            FrameGraphId<FrameGraphTexture> gbuf3;
        } destroyed;
    };
    auto const& postPass = fg.addPass<PostPassData>("Post pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.lightingBuffer = builder.read(lightingPass->lightingBuffer, FrameGraphTexture::Usage::SAMPLEABLE);
                FrameGraphTexture::Descriptor const desc = builder.getDescriptor(data.lightingBuffer);
                data.backBuffer = builder.create<FrameGraphTexture>("Backbuffer", desc);
                data.backBuffer = builder.declareRenderPass(data.backBuffer);
                data.destroyed.depth = lightingPass->depth;
                data.destroyed.gbuf1 = lightingPass->gbuf1;
                data.destroyed.gbuf2 = lightingPass->gbuf2;
                data.destroyed.gbuf3 = lightingPass->gbuf3;
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                postPassExecuted++;
                FrameGraphTexture const& lightingBuffer = resources.get(data.lightingBuffer);
                FrameGraphTexture const& backBuffer = resources.get(data.backBuffer);
                EXPECT_TRUE((bool)lightingBuffer.handle);
                EXPECT_TRUE((bool)backBuffer.handle);

                EXPECT_EQ(resources.getUsage(data.lightingBuffer), FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                EXPECT_EQ(resources.getUsage(data.backBuffer),                                   FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                auto rp = resources.getRenderPassInfo();
                EXPECT_EQ(rp.params.flags.discardStart,TargetBufferFlags::COLOR0);
                EXPECT_EQ(rp.params.flags.discardEnd, TargetBufferFlags::NONE);
                EXPECT_EQ(rp.params.viewport.width, 16);
                EXPECT_EQ(rp.params.viewport.height, 32);
                EXPECT_TRUE((bool)rp.target);

                EXPECT_ANY_THROW(resources.get(data.destroyed.depth));
                EXPECT_ANY_THROW(resources.get(data.destroyed.gbuf1));
                EXPECT_ANY_THROW(resources.get(data.destroyed.gbuf2));
                EXPECT_ANY_THROW(resources.get(data.destroyed.gbuf3));

                // we need a backdoor to make those checks
//                EXPECT_FALSE((bool)resources.get(data.destroyed.depth).handle);
//                EXPECT_FALSE((bool)resources.get(data.destroyed.gbuf1).handle);
//                EXPECT_FALSE((bool)resources.get(data.destroyed.gbuf2).handle);
//                EXPECT_FALSE((bool)resources.get(data.destroyed.gbuf3).handle);
//                EXPECT_EQ(resources.getUsage(data.destroyed.depth), FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
//                EXPECT_EQ(resources.getUsage(data.destroyed.gbuf1),                              FrameGraphTexture::Usage::COLOR_ATTACHMENT);
//                EXPECT_EQ(resources.getUsage(data.destroyed.gbuf2), FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);
//                EXPECT_EQ(resources.getUsage(data.destroyed.gbuf3), FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);
            });

    fg.present(postPass->backBuffer);

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    EXPECT_TRUE(fg.isCulled(culledPass));

    fg.execute(driverApi);
    EXPECT_EQ(depthPassExecuted, 1);
    EXPECT_EQ(gBufferPassExecuted, 1);
    EXPECT_EQ(lightingPassExecuted, 1);
    EXPECT_EQ(postPassExecuted, 1);
}

TEST_F(FrameGraphTest, ImportResource) {
    FrameGraphTexture const outputTexture{ .handle = Handle<HwTexture>{ 0x1234 }};
    FrameGraphTexture const inputTexture{ .handle = Handle<HwTexture>{ 0x3141 }};

    FrameGraphId<FrameGraphTexture> output = fg.import("Imported output texture", FrameGraphTexture::Descriptor{
            .width = 320, .height = 200 }, FrameGraphTexture::Usage::COLOR_ATTACHMENT, outputTexture);
    FrameGraphId<FrameGraphTexture> const input = fg.import("Imported input texture", FrameGraphTexture::Descriptor{
            .width = 640, .height = 400 }, FrameGraphTexture::Usage::SAMPLEABLE, inputTexture);

    EXPECT_TRUE(fg.isValid(output));
    EXPECT_TRUE(fg.isValid(input));

    struct PassData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };
    bool executed = false;
    auto const& pass = fg.addPass<PassData>("Pass", [&](FrameGraph::Builder& builder, auto& data) {
                auto const& descOutput = builder.getDescriptor(output);
                EXPECT_EQ(descOutput.width, 320);
                EXPECT_EQ(descOutput.height, 200);

                auto const& descInput = builder.getDescriptor(input);
                EXPECT_EQ(descInput.width, 640);
                EXPECT_EQ(descInput.height, 400);

                EXPECT_ANY_THROW( output = builder.write(output, FrameGraphTexture::Usage::UPLOADABLE) );

                data.output = builder.write(output, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                EXPECT_TRUE(fg.isValid(output)); // output is expect valid here because we never read before
                EXPECT_TRUE(fg.isValid(data.output));

                data.input = builder.read(input, FrameGraphTexture::Usage::SAMPLEABLE);
                EXPECT_TRUE(fg.isValid(data.input));
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                executed = true;
                FrameGraphTexture const& output = resources.get(data.output);
                FrameGraphTexture const& input = resources.get(data.input);
                EXPECT_EQ(output.handle.getId(), 0x1234);
                EXPECT_EQ(input.handle.getId(), 0x3141);
            });

    fg.present(pass->output);

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    fg.execute(driverApi);
    EXPECT_TRUE(executed);
}

TEST_F(FrameGraphTest, ForwardResource) {
    bool lightingExecuted = false;
    bool debugExecuted = false;

    struct LightingPassData {
        FrameGraphId<FrameGraphTexture> output;
    };
    auto const& lightingPass = fg.addPass<LightingPassData>("Lighting pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.output = builder.createTexture("lighting output",
                        { .width = 640, .height = 400 });
                data.output = builder.write(data.output, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
            },
            [&](FrameGraphResources const& resources, auto const& data,
                    DriverApi& driver) {
                lightingExecuted = true;
                auto const& desc = resources.getDescriptor(data.output);

                EXPECT_EQ(resources.getUsage(data.output),
                        FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                EXPECT_EQ(desc.width, 32);

                EXPECT_EQ(desc.height, 64);
            });


    struct DebugPassData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };
    auto const& debugPass = fg.addPass<DebugPassData>("Debug pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.createTexture("debug input", { .width = 32, .height = 64 });
                data.output = builder.createTexture("debug output", { .width = 640, .height = 400 });
                data.input = builder.sample(data.input);
                data.output = builder.write(data.output);
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                debugExecuted = true;
                auto const& desc = resources.getDescriptor(data.input);

                EXPECT_EQ(resources.getUsage(data.input),
                        FrameGraphTexture::Usage::SAMPLEABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                EXPECT_EQ(desc.width, 32);

                EXPECT_EQ(desc.height, 64);
            });

    fg.present(debugPass->output);

    auto const input = fg.forwardResource(debugPass->input, lightingPass->output);

    EXPECT_TRUE(fg.isValid(input));

    EXPECT_FALSE(fg.isValid(lightingPass->output));

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    EXPECT_TRUE(!fg.isCulled(lightingPass));
    EXPECT_TRUE(!fg.isCulled(debugPass));

    fg.execute(driverApi);
    EXPECT_TRUE(lightingExecuted);
    EXPECT_TRUE(debugExecuted);
}

TEST_F(FrameGraphTest, ForwardImportedResource) {

    const Handle<HwRenderTarget> outputRenderTarget{ 0x1234 };
    FrameGraphId<FrameGraphTexture> const output = fg.import("outputRenderTarget",
            { .viewport = { 0, 0, 320, 200 } }, outputRenderTarget);

    struct LightingPassData {
        FrameGraphId<FrameGraphTexture> output;
    };
    bool lightingExecuted = false;
    auto const& lightingPass = fg.addPass<LightingPassData>("Lighting pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.output = builder.createTexture("lighting output",
                        { .width = 32, .height = 32 });
                data.output = builder.declareRenderPass(data.output);
            },
            [&](FrameGraphResources const& resources, auto const& data,
                    DriverApi& driver) {
                lightingExecuted = true;
                auto const& desc = resources.getDescriptor(data.output);
                auto const rp = resources.getRenderPassInfo();

                EXPECT_EQ(rp.target.getId(), 0x1234);

                EXPECT_EQ(resources.getUsage(data.output),
                        FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                EXPECT_EQ(desc.width, 320);

                EXPECT_EQ(desc.height, 200);
            });

    fg.present(lightingPass->output);

    fg.forwardResource(output, lightingPass->output);

    EXPECT_FALSE(fg.isValid(lightingPass->output));

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    EXPECT_TRUE(!fg.isCulled(lightingPass));

    fg.execute(driverApi);
    EXPECT_TRUE(lightingExecuted);
}

TEST_F(FrameGraphTest, SubResourcesWrite) {
    bool passExecuted = false;
    bool debugPassExecuted = false;

    struct PassData {
        FrameGraphId<FrameGraphTexture> output;
        FrameGraphId<FrameGraphTexture> outputs[4];
    };
    auto const& pass = fg.addPass<PassData>("Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.output = builder.create<FrameGraphTexture>("Color buffer", {.width=16, .height=32, .levels=4});
                for (int i = 0; i < 4; i++) {
                    data.outputs[i] = builder.createSubresource(data.output, "Color mip", { .level=uint8_t(i) });
                }
                EXPECT_TRUE(fg.isValid(data.output));
                EXPECT_TRUE(fg.isValid(data.outputs[0]));
                EXPECT_TRUE(fg.isValid(data.outputs[1]));
                EXPECT_TRUE(fg.isValid(data.outputs[2]));
                EXPECT_TRUE(fg.isValid(data.outputs[3]));

                auto const& desc0 = builder.getDescriptor(data.output);
                for (int i = 0; i < 4; i++) {
                    auto const& desc = builder.getDescriptor(data.outputs[i]);
                    EXPECT_EQ(desc.width, FTexture::valueForLevel(i, desc0.width));
                    EXPECT_EQ(desc.height, FTexture::valueForLevel(i, desc0.height));
                    EXPECT_EQ(desc.levels, 1);
                }

                for (int i = 0; i < 4; i++) {
                    data.outputs[i] = builder.write(data.outputs[i], FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    data.outputs[i] = builder.declareRenderPass(data.outputs[i]);
                }

                EXPECT_TRUE(fg.isValid(data.outputs[0]));
                EXPECT_TRUE(fg.isValid(data.outputs[1]));
                EXPECT_TRUE(fg.isValid(data.outputs[2]));
                EXPECT_TRUE(fg.isValid(data.outputs[3]));
            },
            [&](FrameGraphResources const& resources, auto const& data,
                    DriverApi& driver) {
                passExecuted = true;
                EXPECT_ANY_THROW(resources.get(data.output));

                EXPECT_TRUE(resources.get(data.outputs[0]).handle);
                EXPECT_TRUE(resources.get(data.outputs[1]).handle);
                EXPECT_TRUE(resources.get(data.outputs[2]).handle);
                EXPECT_TRUE(resources.get(data.outputs[3]).handle);

                EXPECT_TRUE(any(resources.getUsage(data.outputs[0]) & FrameGraphTexture::Usage::COLOR_ATTACHMENT));
                EXPECT_TRUE(any(resources.getUsage(data.outputs[0]) & FrameGraphTexture::Usage::SAMPLEABLE));

                EXPECT_EQ(resources.getUsage(data.outputs[1]), FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                EXPECT_EQ(resources.getUsage(data.outputs[2]), FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                EXPECT_EQ(resources.getUsage(data.outputs[3]), FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                auto rp0 = resources.getRenderPassInfo(0);
                auto rp1 = resources.getRenderPassInfo(1);
                auto rp2 = resources.getRenderPassInfo(2);
                auto rp3 = resources.getRenderPassInfo(3);
                EXPECT_TRUE(rp0.target);
                EXPECT_TRUE(rp1.target);
                EXPECT_TRUE(rp2.target);
                EXPECT_TRUE(rp3.target);

                EXPECT_EQ(resources.getSubResourceDescriptor(data.outputs[0]).level, 0);
                EXPECT_EQ(resources.getSubResourceDescriptor(data.outputs[1]).level, 1);
                EXPECT_EQ(resources.getSubResourceDescriptor(data.outputs[2]).level, 2);
                EXPECT_EQ(resources.getSubResourceDescriptor(data.outputs[3]).level, 3);

                EXPECT_EQ(rp0.params.flags.discardStart,TargetBufferFlags::COLOR0);
                EXPECT_EQ(rp1.params.flags.discardStart,TargetBufferFlags::COLOR0);
                EXPECT_EQ(rp2.params.flags.discardStart,TargetBufferFlags::COLOR0);
                EXPECT_EQ(rp3.params.flags.discardStart,TargetBufferFlags::COLOR0);

                EXPECT_EQ(rp0.params.flags.discardEnd, TargetBufferFlags::NONE);
                EXPECT_EQ(rp1.params.flags.discardEnd, TargetBufferFlags::NONE);
                EXPECT_EQ(rp2.params.flags.discardEnd, TargetBufferFlags::NONE);
                EXPECT_EQ(rp3.params.flags.discardEnd, TargetBufferFlags::NONE);
            });

    struct DebugPass {
        FrameGraphId<FrameGraphTexture> debugBuffer;
        FrameGraphId<FrameGraphTexture> subresource;
        FrameGraphId<FrameGraphTexture> out;
    };
    auto const& debugPass = fg.addPass<DebugPass>("DebugPass pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.subresource = builder.read(pass->outputs[0], FrameGraphTexture::Usage::SAMPLEABLE);
                data.out = builder.write(data.subresource, FrameGraphTexture::Usage::UPLOADABLE);
                FrameGraphTexture::Descriptor const desc = builder.getDescriptor(data.subresource);
                data.debugBuffer = builder.create<FrameGraphTexture>("Debug buffer", desc);
                data.debugBuffer = builder.declareRenderPass(data.debugBuffer);
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                debugPassExecuted = true;
                FrameGraphTexture const& debugBuffer = resources.get(data.debugBuffer);
                FrameGraphTexture const& subresource = resources.get(data.subresource);
                EXPECT_TRUE((bool)debugBuffer.handle);
                EXPECT_TRUE((bool)subresource.handle);
                auto const rp = resources.getRenderPassInfo();
                EXPECT_TRUE((bool)rp.target);
            });
    fg.present(debugPass->debugBuffer);
    fg.present(debugPass->out);

    fg.present(pass->output);

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    fg.execute(driverApi);
    EXPECT_TRUE(passExecuted);
    EXPECT_TRUE(debugPassExecuted);
}

TEST_F(FrameGraphTest, SubResourcesRead) {
    bool uploadExecuted = false;
    bool blitExecuted = false;

    struct UploadPassData {
        FrameGraphId<FrameGraphTexture> output;
    };
    auto const& uploadPass = fg.addPass<UploadPassData>("Upload pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.output = builder.create<FrameGraphTexture>("Color buffer", {.width=16, .height=32, .levels=4});
                data.output = builder.write(data.output, FrameGraphTexture::Usage::UPLOADABLE);
                EXPECT_TRUE(fg.isValid(data.output));
            },
            [&](FrameGraphResources const& resources, auto const& data,
                    DriverApi& driver) {
                uploadExecuted = true;
                auto outputDesc = resources.getDescriptor(data.output);
                EXPECT_EQ(outputDesc.width, 16u);
                EXPECT_EQ(outputDesc.height, 32u);
                EXPECT_EQ(outputDesc.levels, 4u);
                auto output = resources.get(data.output);
                EXPECT_TRUE(output.handle);
                EXPECT_EQ(resources.getUsage(data.output),
                        FrameGraphTexture::Usage::UPLOADABLE | FrameGraphTexture::Usage::COLOR_ATTACHMENT);
            });

    struct BlitPassData {
        FrameGraphId<FrameGraphTexture> output;
        FrameGraphId<FrameGraphTexture> inputs[4];
    };
    auto const& blitPass = fg.addPass<BlitPassData>("Blit pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.output = builder.create<FrameGraphTexture>("Output buffer", {.width=16, .height=32});
                data.output = builder.declareRenderPass(data.output);
                for (int i = 0; i < 4; i++) {
                    data.inputs[i] = builder.createSubresource(uploadPass->output, "Color mip", { .level=uint8_t(i) });
                    EXPECT_TRUE(fg.isValid(data.inputs[i]));
                    data.inputs[i] = builder.read(data.inputs[i], FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    EXPECT_TRUE(fg.isValid(data.inputs[i]));
                }
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                blitExecuted = true;
                EXPECT_TRUE(resources.get(data.output).handle);
                for (int i = 0; i < 4; i++) {
                    EXPECT_TRUE(resources.get(data.inputs[i]).handle);
                    EXPECT_EQ(resources.getSubResourceDescriptor(data.inputs[i]).level, uint8_t(i));
                    auto const& desc = resources.getDescriptor(data.inputs[i]);
                    EXPECT_EQ(desc.width, FTexture::valueForLevel(i, 16));
                    EXPECT_EQ(desc.height, FTexture::valueForLevel(i, 32));
                    EXPECT_EQ(desc.levels, 1u);
                    EXPECT_EQ(resources.getUsage(data.inputs[i]),
                            FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                }
            });

    fg.present(blitPass->output);

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    fg.execute(driverApi);
    EXPECT_TRUE(uploadExecuted);
    EXPECT_TRUE(blitExecuted);
}

TEST_F(FrameGraphTest, SubResourcesWriteRead) {
    int upstreamExecuted = 0;
    int mipmapExecuted = 0;

    struct UpstreamPassData {
        FrameGraphId<FrameGraphTexture> output;
    };
    auto const& upstreamPass = fg.addPass<UpstreamPassData>("Upstream pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.output = builder.create<FrameGraphTexture>("Color buffer", {.width=16, .height=32, .levels=4});
                data.output = builder.declareRenderPass(data.output);
                EXPECT_TRUE(fg.isValid(data.output));
            },
            [&](FrameGraphResources const& resources, auto const& data,
                    DriverApi& driver) {
                upstreamExecuted++;
                EXPECT_TRUE(resources.get(data.output).handle);
                EXPECT_TRUE(any(resources.getUsage(data.output) & FrameGraphTexture::Usage::COLOR_ATTACHMENT));
            });

    struct MipmapPassData {
        FrameGraphId<FrameGraphTexture> input;
        FrameGraphId<FrameGraphTexture> output;
    };

    FrameGraphId<FrameGraphTexture> input = upstreamPass->output;
    for (int i = 1; i < 4; i++) {
        auto const& mipmapPass = fg.addPass<MipmapPassData>("Mipmap pass",
                [&](FrameGraph::Builder& builder, auto& data) {
                    data.input = builder.sample(input);
                    data.output = builder.createSubresource(upstreamPass->output, "Mip level buffer", { .level=uint8_t(i) });
                    data.output = builder.declareRenderPass(data.output);
                    EXPECT_TRUE(fg.isValid(data.output));
                    EXPECT_TRUE(fg.isValid(data.input));
                },
                [&](FrameGraphResources const& resources, auto const& data,
                        DriverApi& driver) {
                    mipmapExecuted++;
                    EXPECT_TRUE(resources.get(data.input).handle);
                    EXPECT_TRUE(any(resources.getUsage(data.input) & FrameGraphTexture::Usage::SAMPLEABLE));
                    EXPECT_TRUE(resources.get(data.output).handle);
                    EXPECT_TRUE(any(resources.getUsage(data.output) & FrameGraphTexture::Usage::COLOR_ATTACHMENT));
                });
        input = mipmapPass->output;
    }

    fg.present(upstreamPass->output);

    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    fg.execute(driverApi);
    EXPECT_EQ(upstreamExecuted, 1);
    EXPECT_EQ(mipmapExecuted, 3);
}

TEST_F(FrameGraphTest, WriteResourceReadAsAttachment) {

    // this check s that using a resources as a read-only attachment doesn't set the
    // discard flag on that resource. i.e. that the mere fact of reading a resource as an
    // attachment doesn't make it invalid.
    // see: https://github.com/google/filament/issues/5005

    int writeExecuted = 0;
    int readExecuted = 0;
    int sampleExecuted = 0;

    struct PassData {
        FrameGraphId<FrameGraphTexture> input;
    };
    auto const& writePass = fg.addPass<PassData>("Write Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.create<FrameGraphTexture>("Output buffer", {.width=16, .height=32});
                data.input = builder.write(data.input, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.declareRenderPass("Output target", { .attachments = {
                        .color = { data.input }
                }});
                builder.sideEffect();
            },
            [&](FrameGraphResources const& resources, auto const&, DriverApi&) {
                writeExecuted++;
                auto const rt = resources.getRenderPassInfo();
                EXPECT_EQ(rt.params.flags.discardStart, TargetBufferFlags::COLOR0);
                EXPECT_EQ(rt.params.flags.discardEnd, TargetBufferFlags::NONE);
            });

    fg.addPass<PassData>("Read Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.read(writePass->input, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                builder.declareRenderPass("Input target", { .attachments = {
                        .color = { data.input }
                }});
                builder.sideEffect();
            },
            [&](FrameGraphResources const& resources, auto const&, DriverApi&) {
                readExecuted++;
                auto const rt = resources.getRenderPassInfo();
                EXPECT_EQ(rt.params.flags.discardStart, TargetBufferFlags::NONE);
                EXPECT_EQ(rt.params.flags.discardEnd, TargetBufferFlags::NONE);
            });

    fg.addPass<PassData>("Sample Pass", [&](FrameGraph::Builder& builder, auto& data) {
                data.input = builder.sample(writePass->input);
                builder.sideEffect();
            },
            [&](FrameGraphResources const& resources, auto const& data, DriverApi&) {
                sampleExecuted++;
                EXPECT_TRUE(resources.get(data.input).handle);
                EXPECT_EQ(resources.getUsage(data.input),
                        FrameGraphTexture::Usage::COLOR_ATTACHMENT | FrameGraphTexture::Usage::SAMPLEABLE);
            });


    EXPECT_TRUE(fg.isAcyclic());

    fg.compile();

    fg.execute(driverApi);
    EXPECT_EQ(writeExecuted, 1);
    EXPECT_EQ(readExecuted, 1);
    EXPECT_EQ(sampleExecuted, 1);
}

// ------------------------------------------------------------------------------------------------
// Custom Resources Tests
// ------------------------------------------------------------------------------------------------

struct GenericResource {
    struct Descriptor {};
    struct SubResourceDescriptor {};
    using Usage = uint32_t;
    static constexpr Usage DEFAULT_R_USAGE = 0x1;
    static constexpr Usage DEFAULT_W_USAGE = 0x2;

    static bool sCreated;
    static bool sDestroyed;

    void create(utils::StaticString, Descriptor const&, Usage) { sCreated = true; }
    void destroy() { sDestroyed = true; }

    static void reset() {
        sCreated = false;
        sDestroyed = false;
    }
};
bool GenericResource::sCreated = false;
bool GenericResource::sDestroyed = false;

struct BackendResource {
    struct Descriptor {};
    struct SubResourceDescriptor {};
    using Usage = uint32_t;
    static constexpr Usage DEFAULT_R_USAGE = 0x1;
    static constexpr Usage DEFAULT_W_USAGE = 0x2;

    static bool sCreated;
    static bool sDestroyed;

    void create(DriverApi&, utils::StaticString, Descriptor const&, Usage) { sCreated = true; }
    void destroy(DriverApi&) { sDestroyed = true; }

    static void reset() {
        sCreated = false;
        sDestroyed = false;
    }
};
bool BackendResource::sCreated = false;
bool BackendResource::sDestroyed = false;


TEST_F(FrameGraphTest, GenericCustomResource) {
    GenericResource::reset();
    EXPECT_FALSE(GenericResource::sCreated);
    EXPECT_FALSE(GenericResource::sDestroyed);

    struct PassData {
        FrameGraphId<GenericResource> res;
    };
    fg.addPass<PassData>("Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.res = builder.create<GenericResource>("Generic Resource");
                data.res = builder.write(data.res);
                builder.sideEffect();
            },
            [=](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                EXPECT_TRUE(GenericResource::sCreated);
                EXPECT_FALSE(GenericResource::sDestroyed);
            });

    fg.compile();
    fg.execute(driverApi);

    EXPECT_TRUE(GenericResource::sCreated);
    EXPECT_TRUE(GenericResource::sDestroyed);
}

TEST_F(FrameGraphTest, BackendCustomResource) {
    BackendResource::reset();
    EXPECT_FALSE(BackendResource::sCreated);
    EXPECT_FALSE(BackendResource::sDestroyed);

    struct PassData {
        FrameGraphId<BackendResource> res;
    };
    fg.addPass<PassData>("Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.res = builder.create<BackendResource>("Backend Resource");
                data.res = builder.write(data.res);
                builder.sideEffect();
            },
            [=](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
                EXPECT_TRUE(BackendResource::sCreated);
                EXPECT_FALSE(BackendResource::sDestroyed);
            });

    fg.compile();
    fg.execute(driverApi);

    EXPECT_TRUE(BackendResource::sCreated);
    EXPECT_TRUE(BackendResource::sDestroyed);
}

TEST_F(FrameGraphTest, MultiPassAttachmentNotTransient) {
    struct Pass1Data {
        FrameGraphId<FrameGraphTexture> singlePassDepth;
        FrameGraphId<FrameGraphTexture> multiPassDepth;
    };
    auto const& pass1 = fg.addPass<Pass1Data>("Pass1",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.singlePassDepth = builder.createTexture("singlePassDepth", {
                        .width = 64, .height = 64, .format = TextureFormat::DEPTH32F });
                data.singlePassDepth = builder.write(data.singlePassDepth,
                        FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                data.multiPassDepth = builder.createTexture("multiPassDepth", {
                        .width = 64, .height = 64, .format = TextureFormat::DEPTH32F });
                data.multiPassDepth = builder.write(data.multiPassDepth,
                        FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                builder.declareRenderPass("Pass1 RT", {
                        .attachments = { .depth = data.multiPassDepth } });
                builder.sideEffect();
            },
            [](FrameGraphResources const&, auto const&, DriverApi&) {});

    struct Pass2Data {
        FrameGraphId<FrameGraphTexture> multiPassDepth;
    };
    fg.addPass<Pass2Data>("Pass2",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.multiPassDepth = builder.read(pass1->multiPassDepth,
                        FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                builder.declareRenderPass("Pass2 RT", {
                        .attachments = { .depth = data.multiPassDepth } });
                builder.sideEffect();
            },
            [](FrameGraphResources const&, auto const&, DriverApi&) {});

    fg.compile();
    fg.execute(driverApi);

    // Single-pass attachment-only texture remains attachment-only (transient-eligible).
    ASSERT_TRUE(resourceAllocator.createdUsages.count("singlePassDepth"));
    EXPECT_TRUE(none(resourceAllocator.createdUsages["singlePassDepth"] &
                     ~TextureUsage::ALL_ATTACHMENTS));

    // Multi-pass attachment-only texture must not be transient-only.
    ASSERT_TRUE(resourceAllocator.createdUsages.count("multiPassDepth"));
    EXPECT_FALSE(none(resourceAllocator.createdUsages["multiPassDepth"] &
                      ~TextureUsage::ALL_ATTACHMENTS));
}
