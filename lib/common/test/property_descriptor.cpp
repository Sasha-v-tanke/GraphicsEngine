#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

// clang-format off: STYLE.md orders third-party headers before project headers.
#include <gtest/gtest.h>

#include <GraphicsEngine/lib/common/ecs_property_access.h>
#include <GraphicsEngine/lib/common/metadata.h>
#include <GraphicsEngine/lib/thread/task/task_system.h>
#include <GraphicsEngine/scene/scene.h>
// clang-format on

namespace {

using NCommon::EcsPropertyAccess;
using NCommon::EPropertyError;
using NCommon::EPropertyFlag;
using NCommon::EPropertyKind;
using NCommon::ETypeKind;
using NCommon::MakeProperty;
using NCommon::PropertyCollectionSize;
using NCommon::PropertyDescriptor;
using NCommon::PropertyId;
using NCommon::PropertyOptions;
using NCommon::PropertyPathSegment;
using NCommon::PropertyResult;
using NCommon::PropertyValue;
using NCommon::TypeId;
using NCommon::TypeRegistry;

constexpr TypeId COMPONENT_ID{410};
constexpr TypeId NODE_ID{411};
constexpr TypeId MODE_ID{412};
constexpr PropertyId NODES{1};
constexpr PropertyId LEVEL{2};
constexpr PropertyId MODE{3};
constexpr PropertyId MARKER{4};
constexpr PropertyId BITS{5};
constexpr PropertyId SAMPLES{6};
constexpr PropertyId LABEL{7};

enum class EMode : std::int8_t {
    IDLE = -1,
    ACTIVE = 1,
};

struct Node {
    std::array<std::int16_t, 2> Level{1, 2};
};

struct Settings {
    std::unique_ptr<int> Resource = std::make_unique<int>(13);
    std::vector<Node> Nodes{{}};
    EMode Mode = EMode::IDLE;
    const int Marker = 127;
    std::vector<bool> Bits{false, true};
    float Samples[2]{1.0F, 2.0F};
    std::string Label;
};

void RegisterSettings(TypeRegistry& registry, bool reverse = false, std::int64_t maximum = 10) {
    PropertyOptions range{
            .Flags = EPropertyFlag::PERSISTENT | EPropertyFlag::EDITOR_VISIBLE,
            .Minimum = PropertyValue{std::int64_t{0}},
            .Maximum = PropertyValue{maximum},
            .Default = PropertyValue{std::int64_t{1}},
            .Attributes = {{"unit", "level"}, {"label", "Gain"}},
    };
    PropertyOptions choices{
            .ReferencedType = MODE_ID,
            .EnumValues = {std::int64_t{1}, std::int64_t{-1}},
    };
    if (reverse) {
        std::ranges::reverse(range.Attributes);
        std::ranges::reverse(choices.EnumValues);
    }
    std::vector<PropertyDescriptor> fields{
            MakeProperty<Settings, &Settings::Nodes, NODES.Value>("nodes", {.ReferencedType = NODE_ID}),
            MakeProperty<Settings, &Settings::Mode, MODE.Value>("mode", choices),
            MakeProperty<Settings, &Settings::Marker, MARKER.Value>("marker"),
            MakeProperty<Settings, &Settings::Bits, BITS.Value>("bits", {.Flags = EPropertyFlag::TRANSIENT}),
            MakeProperty<Settings, &Settings::Samples, SAMPLES.Value>("samples"),
            MakeProperty<Settings, &Settings::Label, LABEL.Value>("label"),
    };
    if (reverse) {
        std::ranges::reverse(fields);
        registry.Register<EMode>(MODE_ID, "test.mode");
        registry.Register<Node>(NODE_ID,
                                "test.node",
                                1,
                                ETypeKind::VALUE,
                                {MakeProperty<Node, &Node::Level, LEVEL.Value>("level", range)});
    }
    registry.Register<Settings>(COMPONENT_ID, "test.settings", 1, ETypeKind::COMPONENT, std::move(fields));
    if (!reverse) {
        registry.Register<Node>(NODE_ID,
                                "test.node",
                                1,
                                ETypeKind::VALUE,
                                {MakeProperty<Node, &Node::Level, LEVEL.Value>("level", range)});
        registry.Register<EMode>(MODE_ID, "test.mode");
    }
    registry.Freeze();
}

template<typename T>
void ExpectPropertyError(const PropertyResult<T>& result,
                         EPropertyError code,
                         TypeId type,
                         PropertyId property,
                         std::size_t segment) {
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().Code, code);
    EXPECT_EQ(result.error().Type, type);
    EXPECT_EQ(result.error().Property, property);
    EXPECT_EQ(result.error().Segment, segment);
}

TEST(PropertyDescriptors, AccessesNestedArraysAndVectorsWithoutCopyingComponent) {
    TypeRegistry registry;
    RegisterSettings(registry);
    NScene::Scene scene;
    const NEcs::EntityRef entity = scene.CreateEntity().AddComponent<Settings>();
    scene.CommitPending();

    const int* resource = entity.GetComponent<Settings>().Resource.get();
    const std::array<PropertyPathSegment, 4> level{NODES, std::size_t{0}, LEVEL, std::size_t{1}};
    const std::array<PropertyPathSegment, 1> nodes{NODES};
    const std::array<PropertyPathSegment, 2> bit{BITS, std::size_t{0}};
    const std::array<PropertyPathSegment, 2> sample{SAMPLES, std::size_t{0}};
    const std::array<PropertyPathSegment, 1> label{LABEL};
    EXPECT_EQ(EcsPropertyAccess::Read<Settings>(registry, COMPONENT_ID, entity, nodes),
              PropertyValue{PropertyCollectionSize{1}});
    EXPECT_EQ(EcsPropertyAccess::Read<Settings>(registry, COMPONENT_ID, entity, level), PropertyValue{std::int64_t{2}});
    ASSERT_TRUE(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, level, std::int64_t{7}));
    ASSERT_TRUE(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, bit, true));
    ASSERT_TRUE(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, sample, 3.5));
    ASSERT_TRUE(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, label, std::string{"gain"}));
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, bit, 3.5),
                        EPropertyError::TYPE_MISMATCH,
                        COMPONENT_ID,
                        BITS,
                        1);
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, sample, true),
                        EPropertyError::TYPE_MISMATCH,
                        COMPONENT_ID,
                        SAMPLES,
                        1);
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, label, true),
                        EPropertyError::TYPE_MISMATCH,
                        COMPONENT_ID,
                        LABEL,
                        0);
    const Settings& settings = entity.GetComponent<Settings>();
    EXPECT_EQ(settings.Nodes[0].Level[1], 7);
    EXPECT_TRUE(settings.Bits[0]);
    EXPECT_FLOAT_EQ(settings.Samples[0], 3.5F);
    EXPECT_EQ(settings.Label, "gain");
    EXPECT_EQ(settings.Resource.get(), resource);
    EXPECT_FALSE(registry.Get<Settings>()->GetCapabilities().CopyConstructible);

    const auto descriptor = registry.Get<Node>();
    const PropertyDescriptor* property = descriptor->FindProperty(LEVEL);
    ASSERT_NE(property, nullptr);
    ASSERT_NE(property->Binding, nullptr);
    EXPECT_EQ(property->Binding->GetType()[0].Kind, EPropertyKind::ARRAY);
    EXPECT_EQ(property->Binding->GetType()[0].Extent, 2);
    EXPECT_EQ(property->Binding->GetOptions().Default, PropertyValue{std::int64_t{1}});
    EXPECT_EQ(property->Binding->GetOptions().Attributes[0].Name, "label");
    EXPECT_EQ(property->Binding->GetOptions().Attributes[0].Value, "Gain");
}

TEST(PropertyDescriptors, ReportsValidationErrorsAtTheFailingSegment) {
    TypeRegistry registry;
    RegisterSettings(registry);
    NScene::Scene scene;
    NEcs::EntityRef entity = scene.CreateEntity().AddComponent<Settings>();
    scene.CommitPending();

    const std::array<PropertyPathSegment, 1> marker{MARKER};
    const std::array<PropertyPathSegment, 1> mode{MODE};
    const std::array<PropertyPathSegment, 4> level{NODES, std::size_t{0}, LEVEL, std::size_t{1}};
    const std::array<PropertyPathSegment, 2> overflow{NODES, std::size_t{1}};
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, level, 3.0),
                        EPropertyError::TYPE_MISMATCH,
                        NODE_ID,
                        LEVEL,
                        3);
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, level, std::int64_t{11}),
                        EPropertyError::OUT_OF_RANGE,
                        NODE_ID,
                        LEVEL,
                        3);
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, level, std::int64_t{65536}),
                        EPropertyError::OUT_OF_RANGE,
                        NODE_ID,
                        LEVEL,
                        3);
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, marker, std::int64_t{7}),
                        EPropertyError::READ_ONLY,
                        COMPONENT_ID,
                        MARKER,
                        0);
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, mode, std::int64_t{0}),
                        EPropertyError::INVALID_ENUM,
                        COMPONENT_ID,
                        MODE,
                        0);
    ExpectPropertyError(EcsPropertyAccess::Read<Settings>(registry, COMPONENT_ID, entity, overflow),
                        EPropertyError::INDEX_OUT_OF_RANGE,
                        COMPONENT_ID,
                        NODES,
                        1);
    ExpectPropertyError(EcsPropertyAccess::Read<Node>(registry, COMPONENT_ID, entity, mode),
                        EPropertyError::TYPE_MISMATCH,
                        COMPONENT_ID,
                        MODE,
                        0);
    EXPECT_EQ(entity.GetComponent<Settings>().Mode, EMode::IDLE);
    EXPECT_EQ(entity.GetComponent<Settings>().Nodes[0].Level[1], 2);
    ASSERT_TRUE(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, mode, std::int64_t{1}));
    EXPECT_EQ(entity.GetComponent<Settings>().Mode, EMode::ACTIVE);
}

TEST(PropertyDescriptors, DoesNotEditPendingMissingOrRecycledComponents) {
    TypeRegistry registry;
    RegisterSettings(registry);
    NScene::Scene scene;
    NEcs::EntityRef missing = scene.CreateEntity();
    NEcs::EntityRef entity = scene.CreateEntity().AddComponent<Settings>();
    const std::array<PropertyPathSegment, 1> mode{MODE};

    ExpectPropertyError(EcsPropertyAccess::Read<Settings>(registry, COMPONENT_ID, entity, mode),
                        EPropertyError::ENTITY_PENDING,
                        COMPONENT_ID,
                        MODE,
                        0);
    scene.CommitPending();
    ExpectPropertyError(EcsPropertyAccess::Read<Settings>(registry, COMPONENT_ID, missing, mode),
                        EPropertyError::COMPONENT_MISSING,
                        COMPONENT_ID,
                        MODE,
                        0);
    entity.Destroy();
    scene.CommitPending();
    const NEcs::EntityRef replacement = scene.CreateEntity().AddComponent<Settings>();
    scene.CommitPending();
    EXPECT_EQ(entity.GetReference().Identity.Index, replacement.GetReference().Identity.Index);
    ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, mode, std::int64_t{1}),
                        EPropertyError::ENTITY_UNAVAILABLE,
                        COMPONENT_ID,
                        MODE,
                        0);
    EXPECT_EQ(replacement.GetComponent<Settings>().Mode, EMode::IDLE);
}

template<typename Declaration>
struct PropertySystem {
    using Access = NEcs::NSystem::Access<Declaration>;

    const TypeRegistry& Registry;
    NEcs::EntityReference Identity;
    NEcs::EntityRef& Saved;

    void Update(NEcs::NSystem::SystemContext<Access>& context) {
        Saved = context.GetEntity(Identity);
        const std::array<PropertyPathSegment, 1> mode{MODE};
        ASSERT_TRUE(EcsPropertyAccess::Read<Settings>(Registry, COMPONENT_ID, Saved, mode));
        const PropertyResult<void> result =
                EcsPropertyAccess::Write<Settings>(Registry, COMPONENT_ID, Saved, mode, std::int64_t{1});
        if constexpr (std::is_same_v<Declaration, NEcs::NSystem::Write<Settings>>) {
            EXPECT_TRUE(result);
        } else {
            ExpectPropertyError(result, EPropertyError::ECS_ACCESS, COMPONENT_ID, MODE, 0);
        }
    }
};

TEST(PropertyDescriptors, RespectsSystemDeclarationsAndInvocationLifetime) {
    TypeRegistry registry;
    RegisterSettings(registry);
    const std::array<PropertyPathSegment, 1> mode{MODE};

    for (bool canWrite: {false, true}) {
        NScene::Scene scene;
        NEcs::EntityRef saved;
        const NEcs::EntityRef entity = scene.CreateEntity().AddComponent<Settings>();
        if (canWrite) {
            scene.AddSystem<PropertySystem<NEcs::NSystem::Write<Settings>>>(registry, entity.GetReference(), saved);
        } else {
            scene.AddSystem<PropertySystem<NEcs::NSystem::Read<Settings>>>(registry, entity.GetReference(), saved);
        }
        NCommon::TaskSystem tasks{2};
        scene.GetWorld().RunSystems(tasks);
        EXPECT_EQ(entity.GetComponent<Settings>().Mode, canWrite ? EMode::ACTIVE : EMode::IDLE);
        ExpectPropertyError(EcsPropertyAccess::Read<Settings>(registry, COMPONENT_ID, saved, mode),
                            EPropertyError::ECS_ACCESS,
                            COMPONENT_ID,
                            MODE,
                            0);
    }
}

TEST(PropertyDescriptors, FingerprintUsesCanonicalMetadataAndNestedSchema) {
    TypeRegistry first;
    RegisterSettings(first);
    TypeRegistry second;
    RegisterSettings(second, true);
    TypeRegistry changed;
    RegisterSettings(changed, false, 12);
    EXPECT_EQ(first.GetSchemaFingerprint(), second.GetSchemaFingerprint());
    EXPECT_NE(first.GetSchemaFingerprint(), changed.GetSchemaFingerprint());
}

TEST(PropertyDescriptors, FloatWritesHonorRepresentableBoundsBeforeMutation) {
    const float upper = std::nextafter(0.1F, 0.0F);
    const float lower = -upper;
    TypeRegistry registry;
    registry.Register<Settings>(
            COMPONENT_ID,
            "test.settings",
            1,
            ETypeKind::COMPONENT,
            {MakeProperty<Settings, &Settings::Samples, SAMPLES.Value>(
                    "samples",
                    {.Minimum = PropertyValue{-0.1}, .Maximum = PropertyValue{0.1}, .Default = PropertyValue{0.03}})});
    registry.Freeze();

    const auto descriptor = registry.Get<Settings>();
    const PropertyOptions& options = descriptor->FindProperty(SAMPLES)->Binding->GetOptions();
    EXPECT_EQ(options.Minimum, PropertyValue{static_cast<double>(lower)});
    EXPECT_EQ(options.Maximum, PropertyValue{static_cast<double>(upper)});
    EXPECT_EQ(options.Default, PropertyValue{static_cast<double>(0.03F)});

    NScene::Scene scene;
    const NEcs::EntityRef entity = scene.CreateEntity().AddComponent<Settings>();
    scene.CommitPending();
    const std::array<PropertyPathSegment, 2> path{SAMPLES, std::size_t{0}};
    for (const double invalid: {0.1,
                                -0.1,
                                std::nextafter(0.1, 0.0),
                                std::nextafter(-0.1, 0.0),
                                std::numeric_limits<double>::infinity(),
                                std::numeric_limits<double>::max()}) {
        ExpectPropertyError(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, path, invalid),
                            EPropertyError::OUT_OF_RANGE,
                            COMPONENT_ID,
                            SAMPLES,
                            1);
        EXPECT_EQ(entity.GetComponent<Settings>().Samples[0], 1.0F);
    }
    const double even = 0.03125;
    const double odd = static_cast<double>(std::nextafter(0.03125F, 1.0F));
    ASSERT_TRUE(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, path, (even + odd) * 0.5));
    EXPECT_EQ(entity.GetComponent<Settings>().Samples[0], 0.03125F);
    ASSERT_TRUE(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, path, static_cast<double>(upper)));
    EXPECT_EQ(entity.GetComponent<Settings>().Samples[0], upper);
    ASSERT_TRUE(EcsPropertyAccess::Write<Settings>(registry, COMPONENT_ID, entity, path, static_cast<double>(lower)));
    EXPECT_EQ(entity.GetComponent<Settings>().Samples[0], lower);
}

TEST(PropertyDescriptors, RejectsFloatDefaultsAndIntervalsWithoutARepresentableValue) {
    TypeRegistry registry;
    EXPECT_THROW(registry.Register<Settings>(COMPONENT_ID,
                                             "test.settings",
                                             1,
                                             ETypeKind::COMPONENT,
                                             {MakeProperty<Settings, &Settings::Samples, SAMPLES.Value>(
                                                     "samples",
                                                     {.Maximum = PropertyValue{0.1}, .Default = PropertyValue{0.1}})}),
                 NCommon::Exception);
    EXPECT_THROW(registry.Register<Settings>(COMPONENT_ID,
                                             "test.settings",
                                             1,
                                             ETypeKind::COMPONENT,
                                             {MakeProperty<Settings, &Settings::Samples, SAMPLES.Value>(
                                                     "samples",
                                                     {.Minimum = PropertyValue{0.1}, .Maximum = PropertyValue{0.1}})}),
                 NCommon::Exception);
}

template<typename T>
struct DeclaredField {
    T Value{};
};

template<typename T>
std::uint64_t DeclarationFingerprint(TypeId declaredTypeId = {}) {
    TypeRegistry registry;
    using Record = DeclaredField<T>;
    registry.Register<Record>(COMPONENT_ID,
                              "test.declaration",
                              1,
                              ETypeKind::VALUE,
                              {NCommon::MakeFieldMetadata<Record, &Record::Value, 1>("value", declaredTypeId)});
    registry.Freeze();
    return registry.GetSchemaFingerprint();
}

TEST(PropertyDescriptors, FingerprintIncludesDeclarationOnlyTypes) {
    EXPECT_NE(DeclarationFingerprint<float>(), DeclarationFingerprint<std::int32_t>());
    const std::uint64_t two = DeclarationFingerprint<std::array<std::int32_t, 2>>();
    const std::uint64_t three = DeclarationFingerprint<std::array<std::int32_t, 3>>();
    EXPECT_NE(two, three);
    EXPECT_EQ(two, DeclarationFingerprint<std::int32_t[2]>());
    EXPECT_NE(DeclarationFingerprint<Node>({12}), DeclarationFingerprint<Node>({13}));

    TypeRegistry legacy;
    using Record = DeclaredField<Node>;
    legacy.Register<Record>(COMPONENT_ID,
                            "test.declaration",
                            1,
                            ETypeKind::VALUE,
                            {NCommon::MakeFieldMetadata<Record, &Record::Value, 1>("value")});
    legacy.Freeze();
    EXPECT_EQ(legacy.Get<Record>()->GetFields().size(), 1);
    EXPECT_THROW((void)legacy.GetSchemaFingerprint(), NCommon::Exception);
}

TEST(PropertyDescriptors, RejectsInvalidDefaultsAndUnregisteredNestedTypes) {
    TypeRegistry registry;
    EXPECT_THROW(registry.Register<Node>(
                         NODE_ID,
                         "test.node",
                         1,
                         ETypeKind::VALUE,
                         {MakeProperty<Node, &Node::Level, LEVEL.Value>("level",
                                                                        {.Maximum = PropertyValue{std::int64_t{3}},
                                                                         .Default = PropertyValue{std::int64_t{4}}})}),
                 NCommon::Exception);

    registry.Register<Settings>(
            COMPONENT_ID,
            "test.settings",
            1,
            ETypeKind::COMPONENT,
            {MakeProperty<Settings, &Settings::Nodes, NODES.Value>("nodes", {.ReferencedType = NODE_ID})});
    EXPECT_THROW(registry.Freeze(), NCommon::Exception);
    EXPECT_FALSE(registry.IsFrozen());
    registry.Register<Node>(NODE_ID, "test.node");
    EXPECT_NO_THROW(registry.Freeze());
}

} // namespace
