#include "UnrealKit/Export/MapReader.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <format>
#include <mutex>
#include <numbers>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "Engine/Source/Runtime/CoreUObject/UObject/PropertyAccess.h"
#include "Engine/Source/Runtime/CoreUObject/UObject/Script.h"
#include "Engine/Source/Runtime/CoreUObject/UObject/UObjectHash.h"
#include "Engine/Source/Runtime/CoreUObject/UObject/UnrealType.h"
#include "Engine/Source/Runtime/Engine/Components/DirectionalLightComponent.h"
#include "Engine/Source/Runtime/Engine/Components/RectLightComponent.h"
#include "Engine/Source/Runtime/Engine/Components/SkinnedMeshComponent.h"
#include "Engine/Source/Runtime/Engine/Components/SkyLightComponent.h"
#include "Engine/Source/Runtime/Engine/Components/SpotLightComponent.h"
#include "Engine/Source/Runtime/Engine/Components/StaticMeshComponent.h"
#include "Engine/Source/Runtime/Engine/Engine/Level.h"
#include "Engine/Source/Runtime/Engine/Engine/LevelStreaming.h"
#include "Engine/Source/Runtime/Engine/Engine/LevelStreamingVolume.h"
#include "Engine/Source/Runtime/Engine/Engine/TextureCube.h"
#include "Engine/Source/Runtime/Engine/Engine/World.h"
#include "Engine/Source/Runtime/Engine/GameFramework/Actor.h"
#include "Engine/Source/Runtime/Engine/GameFramework/WorldSettings.h"
#include "Engine/Source/Runtime/Engine/LevelInstance/LevelInstanceActor.h"
#include "Engine/Source/Runtime/Engine/Materials/MaterialInterface.h"
#include "Engine/Source/Runtime/Engine/PackedLevelActor/PackedLevelActor.h"
#include "Engine/Source/Runtime/Engine/WorldPartition/RuntimeHashSet/WorldPartitionRuntimeHashSet.h"
#include "Engine/Source/Runtime/Engine/WorldPartition/WorldPartition.h"
#include "Engine/Source/Runtime/Engine/WorldPartition/WorldPartitionLevelStreamingDynamic.h"
#include "Engine/Source/Runtime/Engine/WorldPartition/WorldPartitionRuntimeSpatialHash.h"
#include "UnrealKit/Assets/Reading.h"
#include "UnrealKit/Core/Log.h"
#include "UnrealKit/Scene/InstancedMesh.h"
#include "UnrealKit/Scene/Matrix.h"

namespace UnrealKit::Export {
namespace {

using namespace Assets::Reading;
using ue::FName;
using ue::FTransform;
using ue::UObject;
using ue::USceneComponent;

struct Node {
    std::string path;
    std::string name;
    std::string mesh;
    std::vector<MaterialOverride> materials;
    int parent = -1;
    FTransform transform;
    std::optional<Scene::SceneInstances> instances;
    std::vector<std::uint8_t> colors;
    const ue::ULightComponentBase* light = nullptr;
    bool castShadow = true;
    int sortPriority = 0;
    bool reverseCulling = false;
};

bool isA(const UObject& value, const std::string_view className) {
    for (const ue::UStruct* type = value.GetClass(); type != nullptr; type = type->GetSuperStruct())
        if (type->GetFName() == FName(className))
            return true;
    return false;
}

bool isVisible(const UObject& value, const std::vector<std::string>& hiddenClasses) {
    for (const std::string& hidden : hiddenClasses)
        if (isA(value, hidden))
            return false;
    if (const auto* primitive = ue::Cast<ue::UPrimitiveComponent>(&value);
        primitive != nullptr && (!primitive->bRenderInMainPass || Assets::Reading::value<bool>(*primitive, "bEarlyZPassAggregatedMesh", false)))
        return false;
    if (const auto* actor = ue::Cast<ue::AActor>(&value))
        return !actor->IsHidden() && !actor->IsEditorOnly();
    if (const auto* component = ue::Cast<USceneComponent>(&value))
        return component->IsVisible() && !component->bHiddenInGame && !component->bIsEditorOnly && !component->bRenderInTargetViewMode;
    return true;
}

std::string meshPath(const USceneComponent& component) {
    if (const auto* staticMesh = ue::Cast<ue::UStaticMeshComponent>(&component))
        return pathOf(staticMesh->GetStaticMesh());
    if (const auto* skinned = ue::Cast<ue::USkinnedMeshComponent>(&component))
        return pathOf(skinned->GetSkinnedAsset());
    return {};
}

std::vector<MaterialOverride> materialsOf(const USceneComponent& component) {
    const auto* mesh = ue::Cast<ue::UMeshComponent>(&component);
    if (mesh == nullptr)
        return {};
    std::vector<MaterialOverride> result;
    result.reserve(static_cast<std::size_t>(mesh->OverrideMaterials.Num()));
    for (const ue::UMaterialInterface* material : mesh->OverrideMaterials)
        result.push_back(overrideOf(material));
    return result;
}

std::vector<std::uint8_t> colorsOf(const USceneComponent& component) {
    const auto* staticMesh = ue::Cast<ue::UStaticMeshComponent>(&component);
    if (staticMesh == nullptr || staticMesh->LODData.IsEmpty() || !staticMesh->LODData[0].OverrideVertexColors)
        return {};
    const ue::TArray<ue::FColor>& overrideColors = staticMesh->LODData[0].OverrideVertexColors->GetVertexData();
    std::vector<std::uint8_t> result;
    result.reserve(static_cast<std::size_t>(overrideColors.Num()) * 4);
    for (const ue::FColor& color : overrideColors)
        result.insert(result.end(), {color.R, color.G, color.B, color.A});
    return result;
}

float candelas(const ue::ULightComponent& light) {
    return light.ComputeLightBrightness() / (100.0f * 100.0f);
}

float unitlessCandelas(const ue::UPointLightComponent& light) {
    const float metres = light.AttenuationRadius / 2 / 100.0f;
    return light.ComputeLightBrightness() * std::pow(0.75f, light.LightFalloffExponent) * metres * metres;
}

std::optional<Scene::SceneLight> lightOf(const ue::ULightComponentBase& light, std::string key, std::string name) {
    if (!light.bAffectsWorld)
        return std::nullopt;
    ue::FLinearColor color(light.LightColor);
    if (const auto* colored = ue::Cast<ue::ULightComponent>(&light); colored != nullptr && colored->bUseTemperature)
        color *= ue::FLinearColor::MakeFromColorTemperature(colored->Temperature);
    Scene::SceneLight result{.key = std::move(key), .name = std::move(name), .color = {color.R, color.G, color.B}};
    if (const auto* sky = ue::Cast<ue::USkyLightComponent>(&light)) {
        const ue::FLinearColor lower = sky->LowerHemisphereColor;
        result.type = Scene::LightType::Sky;
        result.intensity = sky->Intensity;
        if (sky->SourceType == ue::SLS_SpecifiedCubemap)
            result.image = pathOf(sky->Cubemap);
        result.sourceCubemapAngle = sky->SourceCubemapAngle;
        result.lowerHemisphereIsBlack = sky->bLowerHemisphereIsBlack;
        result.lowerHemisphereColor = {lower.R, lower.G, lower.B, lower.A};
        result.indirectLightingIntensity = sky->IndirectLightingIntensity;
        return result;
    }
    result.indirectLightingIntensity = light.IndirectLightingIntensity;
    if (const auto* local = ue::Cast<ue::ULocalLightComponent>(&light))
        result.attenuationRadius = local->AttenuationRadius;
    if (const auto* point = ue::Cast<ue::UPointLightComponent>(&light)) {
        result.inverseSquaredFalloff = point->bUseInverseSquaredFalloff;
        result.lightFalloffExponent = point->LightFalloffExponent;
    }
    if (const auto* spot = ue::Cast<ue::USpotLightComponent>(&light)) {
        constexpr float degrees = 180.0f / std::numbers::pi_v<float>;
        result.type = Scene::LightType::Spot;
        result.intensity = spot->bUseInverseSquaredFalloff ? candelas(*spot) : unitlessCandelas(*spot);
        result.sourceRadius = spot->SourceRadius;
        result.innerConeAngle = std::clamp(spot->InnerConeAngle, 0.0f, 89.0f);
        result.outerConeAngle = spot->GetHalfConeAngle() * degrees;
    } else if (const auto* rect = ue::Cast<ue::URectLightComponent>(&light)) {
        result.type = Scene::LightType::Rect;
        result.intensity = candelas(*rect);
        result.sourceWidth = rect->SourceWidth;
        result.sourceHeight = rect->SourceHeight;
    } else if (const auto* directional = ue::Cast<ue::UDirectionalLightComponent>(&light)) {
        result.type = Scene::LightType::Directional;
        result.intensity = directional->ComputeLightBrightness();
        result.sourceAngle = directional->LightSourceAngle;
    } else if (const auto* point = ue::Cast<ue::UPointLightComponent>(&light)) {
        result.type = Scene::LightType::Point;
        result.intensity = point->bUseInverseSquaredFalloff ? candelas(*point) : unitlessCandelas(*point);
        result.sourceRadius = point->SourceRadius;
    } else {
        return std::nullopt;
    }
    return result;
}

FTransform placementOf(USceneComponent& component, const bool root) {
    const bool relative = component.AttachSocketName.isNone() && !component.bAbsoluteLocation && !component.bAbsoluteRotation && !component.bAbsoluteScale;
    if (!root && relative)
        return component.GetRelativeTransform();
    component.ConditionalUpdateComponentToWorld();
    if (root)
        return component.GetComponentTransform();
    return component.GetComponentTransform().GetRelativeTransform(component.GetAttachParent()->GetComponentTransform());
}

std::vector<ExportMesh> placements(std::vector<Node>& nodes) {
    std::vector<ExportMesh> parts;
    parts.reserve(nodes.size());
    for (Node& node : nodes) {
        ExportMesh& placement = parts.emplace_back();
        placement.name = node.name;
        placement.parent = node.parent;
        placement.matrix = Scene::matrixOf(node.transform);
        placement.castShadow = node.castShadow;
        placement.sortPriority = node.sortPriority;
        placement.reverseCulling = node.reverseCulling;
        if (node.light != nullptr)
            placement.light = lightOf(*node.light, node.path, node.name);
        if (node.instances && node.instances->locations.empty())
            continue;
        placement.meshPath = std::move(node.mesh);
        placement.overrides = std::move(node.materials);
        if (!node.colors.empty()) {
            placement.meshKey = node.path;
            placement.colors = std::move(node.colors);
        }
        placement.instances = std::move(node.instances);
    }
    return parts;
}

}

//! UE shows an HLOD proxy only while its source actors are unloaded or far away, and the map loads every source actor at full detail.
bool isProxy(const ue::AActor& actor) {
    return isA(actor, "WorldPartitionHLOD") || isA(actor, "LODActor");
}

bool isDynamic(const ue::ULevelStreaming& streaming) {
    return isA(streaming, "LevelStreamingDynamic") || isA(streaming, "LevelStreamingKismet");
}

//! ULevelStreamingDynamic::PostLoad sets bShouldBeVisible from bInitiallyVisible; the other streaming levels keep their cooked bShouldBeVisible.
bool initiallyVisible(const ue::ULevelStreaming& streaming) {
    if (!isDynamic(streaming))
        return streaming.bShouldBeVisible;
    bool visible = false;
    ue::GetPropertyValue(&streaming, FName("bInitiallyVisible"), visible);
    return visible;
}

//! FVisibleLevelStreamingSettings: SVB_Loading and SVB_BlockingOnLoad keep the visibility of the level, and SVB_LoadingNotVisible hides it.
bool volumeShows(const ue::ALevelStreamingVolume& volume, const bool visible) {
    switch (volume.StreamingUsage) {
    case ue::SVB_LoadingAndVisibility:
    case ue::SVB_VisibilityBlockingOnLoad:
        return true;
    case ue::SVB_Loading:
    case ue::SVB_BlockingOnLoad:
        return visible;
    default:
        return false;
    }
}

//! The export has no player, so a level shows when the player can stand in one of its enabled volumes that shows it.
bool shownByVolume(const ue::ULevelStreaming& streaming) {
    const bool visible = initiallyVisible(streaming);
    return std::ranges::any_of(streaming.EditorStreamingVolumes, [visible](const ue::ALevelStreamingVolume* volume) {
        return volume != nullptr && !volume->bEditorPreVisOnly && !volume->bDisabled && volumeShows(*volume, visible);
    });
}

//! A game world shows a streaming level when bShouldBeVisible and ShouldBeLoaded hold; a dynamic level starts with bInitiallyLoaded and bInitiallyVisible.
bool shownAtStart(const ue::ULevelStreaming& streaming) {
    if (shownByVolume(streaming) || !isDynamic(streaming))
        return true;
    bool initiallyLoaded = false;
    ue::GetPropertyValue(&streaming, FName("bInitiallyLoaded"), initiallyLoaded);
    return initiallyLoaded && initiallyVisible(streaming);
}

//! UEngine::LoadMap initializes every actor of the game world and then calls UWorld::BeginPlay, which runs the level blueprint.
void play(ue::UWorld& world) {
    //! Two readers of one map share its loaded objects, which playing changes, so one plays the world and the other waits.
    static std::mutex playing;
    const std::scoped_lock lock(playing);
    if (world.HasBegunPlay())
        return;
    ue::FBlueprintCoreDelegates::SetScriptExceptionHandler([](const ue::UObject* object, const ue::FFrame&, const ue::FBlueprintExceptionInfo& info) {
        Core::logWarning("Blueprint script of '{}': {}: {}", pathOf(object), info.Code, info.Message);
    });
    world.WorldType = ue::EWorldType::Game;
    world.AddLevel(world.PersistentLevel);
    const ue::TArray<ue::AActor*> actors(world.PersistentLevel->Actors);
    for (ue::AActor* actor : actors)
        world.InitializeActor(actor);
    world.BeginPlay();
    ue::FBlueprintCoreDelegates::SetScriptExceptionHandler(nullptr);
}

//! A streaming source can reach every cell; HLOD cells show only while their source cells are unloaded, and data layers must activate a cell.
std::vector<const ue::UWorldPartitionRuntimeCell*> streamingCells(const ue::UWorld& world) {
    std::vector<const ue::UWorldPartitionRuntimeCell*> cells;
    const ue::AWorldSettings* settings = world.GetWorldSettings();
    if (settings == nullptr || settings->WorldPartition == nullptr || settings->WorldPartition->RuntimeHash == nullptr)
        return cells;
    const ue::AWorldDataLayers* dataLayers = world.PersistentLevel->WorldDataLayers;
    const ue::EWorldPartitionDataLayersLogicOperator logicOperator = settings->WorldPartition->DataLayersLogicOperator;
    const auto add = [&cells, dataLayers, logicOperator](const ue::TArray<ue::TObjectPtr<ue::UWorldPartitionRuntimeCell>>& found) {
        for (const ue::UWorldPartitionRuntimeCell* cell : found)
            if (cell != nullptr && !cell->bIsHLOD && cell->GetCellEffectiveWantedState(dataLayers, logicOperator) == ue::EDataLayerRuntimeState::Activated)
                cells.push_back(cell);
    };
    const ue::UWorldPartitionRuntimeHash* hash = settings->WorldPartition->RuntimeHash;
    if (const auto* spatial = ue::Cast<ue::UWorldPartitionRuntimeSpatialHash>(hash))
        for (const ue::FSpatialHashStreamingGrid& grid : spatial->StreamingGrids)
            for (const ue::FSpatialHashStreamingGridLevel& level : grid.GridLevels)
                for (const ue::FSpatialHashStreamingGridLayerCell& layer : level.LayerCells)
                    add(layer.GridCells);
    if (const auto* set = ue::Cast<ue::UWorldPartitionRuntimeHashSet>(hash)) {
        add(set->NonSpatiallyLoadedRuntimeCells);
        for (const ue::FRuntimePartitionStreamingData& data : set->RuntimeStreamingData) {
            add(data.StreamingCells);
            add(data.NonStreamingCells);
            add(data.SpatiallyLoadedCells);
            add(data.NonSpatiallyLoadedCells);
        }
    }
    return cells;
}

struct PendingWorld {
    std::string path;
    FTransform transform;
    std::string instance;
};

struct MapReader::State {
    MapRules rules;
    std::deque<PendingWorld> worlds;
    std::unordered_set<std::string> seenWorlds;
    std::unordered_set<std::string> seenNodes;
    std::vector<ue::AActor*> actors;
    std::size_t actorIndex = 0;
    std::string levelName;
    FTransform levelTransform;
    std::string instance;
    int worldsLoaded = 0;

    void enqueue(const std::string& path, const FTransform& transform = FTransform::Identity, const std::string& owner = {}) {
        if (seenWorlds.insert(lowercase(owner + "|" + path)).second)
            worlds.push_back({.path = path, .transform = transform, .instance = owner});
    }

    void enqueue(const ue::ULevelStreaming& streaming) { enqueue(worldPath(toString(streaming.GetWorldAsset().ToString())), streaming.LevelTransform); }

    bool enqueueLevelInstance(const ue::AActor& actor, const FTransform& transform) {
        const auto* levelInstance = ue::Cast<ue::ALevelInstance>(&actor);
        if (levelInstance == nullptr || ue::Cast<ue::APackedLevelActor>(&actor) != nullptr || levelInstance->CookedWorldAsset.IsNull())
            return false;
        enqueue(worldPath(toString(levelInstance->CookedWorldAsset.ToString())), transform, instance + pathOf(&actor));
        return true;
    }

    float getProgress() const {
        const float pending = actors.empty() ? 0.0f : static_cast<float>(actors.size() - actorIndex) / static_cast<float>(actors.size());
        return (static_cast<float>(worldsLoaded) - pending) / static_cast<float>(worldsLoaded + static_cast<int>(worlds.size()));
    }

    std::expected<void, Core::Error> enqueueStreamedLevels(const ue::UWorld& world, const std::stop_token stop) {
        for (const ue::ULevelStreaming* streaming : world.GetStreamingLevels())
            if (streaming != nullptr && !streaming->GetWorldAsset().IsNull() && shownAtStart(*streaming))
                enqueue(*streaming);
        for (const ue::UWorldPartitionRuntimeCell* cell : streamingCells(world))
            if (const auto* streamed = ue::Cast<ue::UWorldPartitionRuntimeLevelStreamingCell>(cell);
                streamed != nullptr && streamed->LevelStreaming != nullptr && !streamed->LevelStreaming->GetWorldAsset().IsNull())
                enqueue(*streamed->LevelStreaming);
        if (!rules.sublevels)
            return {};
        const auto levels = rules.sublevels(world, stop);
        if (!levels)
            return std::unexpected(levels.error());
        for (const std::string& level : *levels)
            enqueue(level);
        return {};
    }

    std::expected<void, Core::Error> loadWorld(const PendingWorld& pending, const std::stop_token stop) {
        const auto loaded = loadObject<ue::UWorld>(pending.path, "map.world", stop);
        if (!loaded)
            return std::unexpected(loaded.error());
        ue::UWorld& world = **loaded;
        if (world.PersistentLevel == nullptr)
            return Core::fail("map.level", std::format("'{}' has no loadable persistent level.", pending.path));
        play(world);
        levelTransform = pending.transform;
        instance = pending.instance;
        if (const ue::AWorldSettings* settings = world.GetWorldSettings(); settings != nullptr && !instance.empty())
            levelTransform = FTransform(settings->LevelInstancePivotOffset) * levelTransform;
        if (worldsLoaded == 0)
            if (auto streamed = enqueueStreamedLevels(world, stop); !streamed)
                return streamed;
        levelName = toString(world.GetFName());
        ++worldsLoaded;
        actors.assign(world.PersistentLevel->Actors.begin(), world.PersistentLevel->Actors.end());
        actorIndex = 0;
        return {};
    }

    bool addComponent(USceneComponent& component, const int parent, const std::unordered_map<const USceneComponent*, std::vector<USceneComponent*>>& children,
                      std::vector<Node>& nodes, const std::stop_token stop) {
        if (stop.stop_requested())
            return false;
        const std::size_t index = nodes.size();
        std::string path = instance + pathOf(&component);
        if (!seenNodes.insert(lowercase(path)).second)
            return false;
        const bool visible = isVisible(component, rules.hiddenClasses);
        Node node{.path = path, .name = toString(component.GetFName()), .parent = parent, .transform = placementOf(component, parent == -1)};
        if (visible) {
            node.mesh = meshPath(component);
            node.materials = materialsOf(component);
            node.colors = colorsOf(component);
            node.instances = Scene::instancesOf(component, path + ":instances", node.colors.empty() ? node.mesh : path);
            node.light = ue::Cast<ue::ULightComponentBase>(&component);
            if (const auto* primitive = ue::Cast<ue::UPrimitiveComponent>(&component)) {
                node.castShadow = primitive->CastShadow;
                node.sortPriority = Assets::Reading::value<int>(*primitive, "TranslucencySortPriority", 0);
                node.reverseCulling = Assets::Reading::value<bool>(*primitive, "bReverseCulling", false);
            }
        }
        nodes.push_back(std::move(node));
        int kept = 0;
        if (const auto found = children.find(&component); found != children.end())
            for (USceneComponent* child : found->second)
                if (addComponent(*child, static_cast<int>(index), children, nodes, stop))
                    ++kept;
        if (!nodes[index].mesh.empty() || nodes[index].light != nullptr || kept > 1)
            return true;
        if (kept == 1) {
            Node& only = nodes[index + 1];
            only.parent = parent;
            only.transform = only.transform * nodes[index].transform;
            for (std::size_t i = index + 2; i < nodes.size(); ++i)
                if (nodes[i].parent > static_cast<int>(index))
                    --nodes[i].parent;
        }
        nodes.erase(nodes.begin() + static_cast<std::ptrdiff_t>(index));
        return kept == 1;
    }
};

MapReader::MapReader(MapRules rules) : state(std::make_unique<State>()) {
    state->rules = std::move(rules);
}

void MapReader::open(const std::string_view path) {
    state->enqueue(worldPath(path));
}

MapReader::~MapReader() = default;
MapReader::MapReader(MapReader&&) noexcept = default;
MapReader& MapReader::operator=(MapReader&&) noexcept = default;

std::expected<std::optional<MapActor>, Core::Error> MapReader::next(const std::stop_token stop) {
    State& map = *state;
    while (true) {
        if (stop.stop_requested())
            return Core::cancelled();
        if (map.actorIndex == map.actors.size()) {
            if (map.worlds.empty())
                return std::nullopt;
            const PendingWorld world = std::move(map.worlds.front());
            map.worlds.pop_front();
            const auto loaded = map.loadWorld(world, stop);
            if (!loaded)
                return std::unexpected(loaded.error());
            continue;
        }
        const ue::AActor* actor = map.actors[map.actorIndex++];
        if (actor == nullptr || !isVisible(*actor, map.rules.hiddenClasses) || isProxy(*actor))
            continue;
        USceneComponent* root = actor->GetRootComponent();
        if (root == nullptr)
            continue;
        if (map.enqueueLevelInstance(*actor, placementOf(*root, true) * map.levelTransform))
            continue;
        ue::TArray<UObject*> subobjects;
        ue::GetObjectsWithOuter(actor, subobjects, false);
        std::unordered_map<const USceneComponent*, std::vector<USceneComponent*>> children;
        bool usable = false;
        for (UObject* subobject : subobjects) {
            auto* component = ue::Cast<USceneComponent>(subobject);
            if (component == nullptr)
                continue;
            usable |=
                ue::Cast<ue::UStaticMeshComponent>(component) || ue::Cast<ue::USkinnedMeshComponent>(component) || ue::Cast<ue::ULightComponentBase>(component);
            if (const USceneComponent* parent = component->GetAttachParent())
                children[parent].push_back(component);
        }
        if (!usable || !map.seenNodes.insert(lowercase(map.instance + pathOf(actor))).second)
            continue;
        std::vector<Node> nodes;
        map.addComponent(*root, -1, children, nodes, stop);
        if (nodes.empty() || stop.stop_requested())
            continue;
        nodes[0].name = toString(actor->GetFName());
        nodes[0].transform = nodes[0].transform * map.levelTransform;
        return MapActor{.category = map.levelName, .parts = placements(nodes), .progress = map.getProgress()};
    }
}

std::string worldPath(const std::string_view path) {
    const std::string_view clean = path.substr(0, path.find(':'));
    if (clean.find('.') != std::string_view::npos)
        return std::string(clean);
    const std::size_t slash = clean.rfind('/');
    return slash == std::string_view::npos ? std::string(clean) : std::format("{}.{}", clean, clean.substr(slash + 1));
}

}
