#include "Body.h"

#include <FactoryClass.h>
#include <MapClass.h>
#include <Surface.h>
#include <VocClass.h>

#include <Ext/BuildingType/Body.h>
#include <Ext/Rules/Body.h>

#include <limits>
#include <utility>

// AI.BasePlan.ParallelDefenses: Players build in both building tabs of the sidebar at the same time, but the
// Construction Yard of the AI only builds one thing at a time. The house has a slot for the second tab as well.
// The game pays, saves and loads what is in there for every house, it just never fills it for the AI.

// How the base plan is searched for the next building, see HouseExt::SkipsBaseNode.
namespace AIDefenseQueueTemp
{
	constexpr int NoLimit = std::numeric_limits<int>::max();

	// The search is for the defense queue, not for the Construction Yard.
	bool ForDefenses = false;
	int FirstNode = 0;
	int NodeLimit = NoLimit;

	// What the Construction Yard does while a building is chosen for the defense queue.
	int YardTypeIndex = -1;
	bool AwaitsPower = false;
}

static inline bool HasAIDefenseQueue(const HouseClass* pHouse)
{
	return RulesExt::Global()->AI_BasePlan_ParallelDefenses && !pHouse->IsControlledByHuman();
}

static inline BuildingTypeClass* GetBuildingType(int typeIndex)
{
	return BuildingTypeClass::Array.GetItemOrDefault(typeIndex);
}

static BuildingTypeClass* GetTypeInDefenseQueue(const HouseClass* pHouse)
{
	const auto pFactory = pHouse->Primary_ForDefenses;
	const auto pBuilding = pFactory ? abstract_cast<BuildingClass*>(pFactory->Object) : nullptr;

	return pBuilding ? pBuilding->Type : nullptr;
}

// Skips what keeps a Construction Yard from building for its own queue as well.
static BuildingClass* GetReadyConYard(const HouseClass* pHouse)
{
	for (const auto pConYard : pHouse->ConYards)
	{
		if (pConYard->IsUnderEMP() || pConYard->IsBeingWarpedOut() || pConYard->IsWarpingIn())
			continue;

		const auto mission = pConYard->GetCurrentMission();

		if (mission != Mission::Construction && mission != Mission::Selling)
			return pConYard;
	}

	return nullptr;
}

static bool IsBaseNodeBuilt(HouseClass* pHouse, int nodeIndex)
{
	using IsBuilt = bool(__thiscall*)(BaseClass*, int nodeIndex);
	return reinterpret_cast<IsBuilt>(0x42E780)(&pHouse->Base, nodeIndex);
}

// Whether the game finds a defense for a placeholder node. It deletes the node if it does not.
static bool CanChooseDefense(HouseClass* pHouse, const DynamicVectorClass<BuildingTypeClass*>& ownedTypes)
{
	using BuildingTypes = DynamicVectorClass<BuildingTypeClass*>;
	using GetDefenses = BuildingTypes*(__thiscall*)(HouseClass*, BuildingTypes*, const BuildingTypes*);

	// Against infantry, vehicles and aircraft.
	for (const auto address : { 0x507B80, 0x507D70, 0x507F60 })
	{
		BuildingTypes defenses;
		reinterpret_cast<GetDefenses>(address)(pHouse, &defenses, &ownedTypes);

		// The items come from the memory of the game.
		if (std::exchange(defenses.IsAllocated, false))
			GameDeleteArray(defenses.Items, static_cast<size_t>(defenses.Capacity));

		if (defenses.Count > 0)
			return true;
	}

	return false;
}

// Whether this node of the base plan is for the defense queue. What the AI does not have the prerequisites for stays
// with the Construction Yard, so that such a node is treated the same way as without the defense queue.
static bool IsDefenseQueueNode(HouseClass* pHouse, int typeIndex)
{
	constexpr int AnyDefense = -1;
	const auto pType = GetBuildingType(typeIndex);

	if (pType ? pType->BuildCat != BuildCat::Combat : typeIndex != AnyDefense)
		return false;

	if (pType && pType == GetTypeInDefenseQueue(pHouse))
		return true;

	DynamicVectorClass<BuildingTypeClass*> ownedTypes;
	ownedTypes.Reserve(pHouse->Buildings.Count);

	for (const auto pBuilding : pHouse->Buildings)
		ownedTypes.AddItem(pBuilding->Type);

	return pType
		? pHouse->AllPrerequisitesAvailable(pType, ownedTypes, ownedTypes.Count)
		: CanChooseDefense(pHouse, ownedTypes);
}

// Each queue only sees its own nodes when it looks for the next building.
bool HouseExt::SkipsBaseNode(HouseClass* pThis, int nodeIndex)
{
	if (!HasAIDefenseQueue(pThis))
		return false;

	if (nodeIndex < AIDefenseQueueTemp::FirstNode || nodeIndex >= AIDefenseQueueTemp::NodeLimit)
		return true;

	// The search skips what is already built anyway. Checking this first saves the look at the prerequisites.
	if (IsBaseNodeBuilt(pThis, nodeIndex))
		return true;

	return IsDefenseQueueNode(pThis, pThis->Base.BaseNodes[nodeIndex].BuildingTypeIndex) != AIDefenseQueueTemp::ForDefenses;
}

static int FindNextConYardNode(HouseClass* pHouse, int firstNode)
{
	using GetNextNodeIndex = int(__thiscall*)(BaseClass*, int typeIndex);
	constexpr int AnyType = -1;

	AIDefenseQueueTemp::FirstNode = firstNode;
	const int nodeIndex = reinterpret_cast<GetNextNodeIndex>(0x42EB50)(&pHouse->Base, AnyType);
	AIDefenseQueueTemp::FirstNode = 0;

	return nodeIndex;
}

// The power that a building in the other queue is going to need.
std::int64_t HouseExt::GetAIPendingPowerDrain(HouseClass* pThis)
{
	if (!HasAIDefenseQueue(pThis))
		return 0;

	const auto pType = AIDefenseQueueTemp::ForDefenses
		? GetBuildingType(AIDefenseQueueTemp::YardTypeIndex)
		: GetTypeInDefenseQueue(pThis);

	return pType ? Math::max(-BuildingTypeExt::GetAIPower(pType), 0LL) : 0;
}

// The buildings of the Construction Yard come first when credits are short.
static bool SavesCreditsForConYard(HouseClass* pHouse, BuildingTypeClass* pYardType)
{
	if (!pYardType)
		return false;

	const auto pFactory = FactoryClass::FindByOwnerAndProduct(pHouse, pYardType);
	const int remainingCost = pFactory ? pFactory->Balance : pYardType->GetActualCost(pHouse);

	if (pHouse->Available_Money() - remainingCost >= RulesClass::Instance->AIAlternateProductionCreditCutoff)
		return false;

	// The refinery pays for everything that comes after it.
	if (pYardType->Refinery)
		return true;

	// Otherwise the AI still gets one defense for each building of the Construction Yard.
	const auto pLastType = GetBuildingType(pHouse->LastBuiltBuildingType);
	return pLastType && pLastType->BuildCat == BuildCat::Combat;
}

void HouseExt::UpdateAIDefenseQueue()
{
	const auto pThis = this->OwnerObject();

	if (pThis->Primary_ForDefenses || !pThis->Production || !GetReadyConYard(pThis))
		return;

	const int yardTypeIndex = pThis->ProducingBuildingTypeIndex;
	const auto pYardType = GetBuildingType(yardTypeIndex);

	// This one had no prerequisites when the Construction Yard started it. It may have them by now.
	if (pYardType && pYardType->BuildCat == BuildCat::Combat)
		return;

	// The game forgets the type of a finished building as soon as it tries to place it, even if units are in the way.
	for (const auto pConYard : pThis->ConYards)
	{
		const auto pFactory = pConYard->Factory;
		const auto pBuilding = pFactory ? abstract_cast<BuildingClass*>(pFactory->Object) : nullptr;

		if (pBuilding && pBuilding->Type->BuildCat == BuildCat::Combat)
			return;
	}

	// Defenses are never more than one other building ahead of the base plan. Otherwise the AI would build all of them
	// before it has the technology for the better ones.
	constexpr int StopNode = -2;
	const int currentNode = FindNextConYardNode(pThis, 0);
	const int nextTypeIndex = currentNode >= 0 ? pThis->Base.BaseNodes[currentNode].BuildingTypeIndex : -1;
	const auto pNextYardType = GetBuildingType(nextTypeIndex);

	// The Construction Yard chooses first, so that the power it needs is known. It does so right after this.
	if (!pYardType && pNextYardType)
		return;

	if (SavesCreditsForConYard(pThis, pYardType))
		return;

	// The game does not build anything behind a stop node.
	const int followingNode = currentNode >= 0 && nextTypeIndex != StopNode
		? FindNextConYardNode(pThis, currentNode + 1)
		: currentNode;

	const auto isPowerPlant = [](BuildingTypeClass* pType) { return pType && BuildingTypeExt::GetAIPower(pType) > 0; };
	const bool awaitsPower = isPowerPlant(pYardType) || isPowerPlant(pNextYardType);

	// Let the game choose the building.
	AIDefenseQueueTemp::ForDefenses = true;
	AIDefenseQueueTemp::NodeLimit = followingNode >= 0 ? followingNode : AIDefenseQueueTemp::NoLimit;
	AIDefenseQueueTemp::YardTypeIndex = yardTypeIndex;
	AIDefenseQueueTemp::AwaitsPower = awaitsPower;
	pThis->ProducingBuildingTypeIndex = -1;

	pThis->AI_BaseConstructionUpdate();

	const auto pType = GetBuildingType(std::exchange(pThis->ProducingBuildingTypeIndex, yardTypeIndex));
	AIDefenseQueueTemp::ForDefenses = false;
	AIDefenseQueueTemp::NodeLimit = AIDefenseQueueTemp::NoLimit;
	AIDefenseQueueTemp::YardTypeIndex = -1;
	AIDefenseQueueTemp::AwaitsPower = false;

	// The defense that the game chose for a placeholder can be from the other tab. The Construction Yard finds it in
	// the base plan from now on.
	if (!pType || pType->BuildCat != BuildCat::Combat)
		return;

	const auto pFactory = GameCreate<FactoryClass>();

	if (!pFactory->DemandProduction(pType, pThis, false))
	{
		GameDelete(pFactory);
		return;
	}

	pThis->Primary_ForDefenses = pFactory;
	pFactory->Unsuspend(false);
}

// The game reserves a cell for the defense of a placeholder node when it is chosen. The Construction Yard does not know
// about it and may have used it in the meantime. The game would give up the defense and build it again, for any free cell
// near the base. Clearing the reserved cell gives it such a cell right away.
static void ClearOccupiedBaseNode(HouseClass* pHouse, const BuildingTypeClass* pType)
{
	// These go on top of other buildings, or have their node deleted by the game if there is no place.
	if (pType->Wall || pType->FirestormWall || pType->Gate || pType->LaserFencePost || pType->PowersUpBuilding[0])
		return;

	using GetNextNode = BaseNodeClass*(__thiscall*)(BaseClass*, int typeIndex);
	const auto pNode = reinterpret_cast<GetNextNode>(0x42EB20)(&pHouse->Base, pType->ArrayIndex);

	if (!pNode || pNode->MapCoords == CellStruct::Empty)
		return;

	for (auto pFoundation = pType->GetFoundationData(false); *pFoundation != CellStruct { 0x7FFF, 0x7FFF }; ++pFoundation)
	{
		const auto pCell = MapClass::Instance.TryGetCellAt(pNode->MapCoords + *pFoundation);

		if (pCell && pCell->GetBuilding())
		{
			pNode->MapCoords = CellStruct::Empty;
			return;
		}
	}
}

// Does what BuildingClass::UpdateFactory (0x4500F0) does for the Construction Yard of the AI.
void HouseExt::PlaceAIDefense()
{
	const auto pThis = this->OwnerObject();
	const auto pFactory = pThis->Primary_ForDefenses;

	if (!pFactory)
		return;

	// Nothing can be placed without a Construction Yard. When one is lost, what no other one can build may be taken
	// away as well, which leaves an empty factory behind.
	const auto pBuilding = abstract_cast<BuildingClass*>(pFactory->Object);
	const bool isLost = !pBuilding || pThis->ConYards.Count <= 0;
	const auto pConYard = GetReadyConYard(pThis);

	if (!isLost && (!pConYard || !pFactory->IsDone() || this->AIDefensePlacementTimer.HasTimeLeft()))
		return;

	// Every building that is placed or given up makes the game forget what the Construction Yard builds, and lets an AI
	// with few credits train units before the next building. With ForbidParallelAIQueues it also lets another Construction
	// Yard start to build.
	const int yardTypeIndex = pThis->ProducingBuildingTypeIndex;
	const auto pBuildingYard = this->Factory_BuildingType;
	const auto alternation = pThis->AIState_1E4;
	auto result = KickOutResult::Failed;

	if (!isLost)
	{
		ClearOccupiedBaseNode(pThis, pBuilding->Type);

		AIDefenseQueueTemp::ForDefenses = true;
		result = pConYard->KickOutUnit(pBuilding, CellStruct::Empty);
		AIDefenseQueueTemp::ForDefenses = false;
	}

	if (result == KickOutResult::Busy)
	{
		constexpr double FramesPerMinute = 900.0;
		this->AIDefensePlacementTimer.Start(static_cast<int>(RulesClass::Instance->PlacementDelay * FramesPerMinute));
	}
	else
	{
		if (result == KickOutResult::Succeeded)
		{
			VocClass::PlayIndexAtPos(pConYard->Type->CreateUnitSound, pConYard->Location);
			pThis->RegisterJustBuilt(pBuilding);
			pConYard->SendCommand(RadioCommand::RequestEndProduction, pConYard); // Plays the production animation
			pFactory->CompletedProduction();
		}
		else
		{
			if (!isLost && pBuilding->Type->Naval)
				pThis->NodeLogic_1F0 = false;

			pFactory->AbandonProduction();
		}

		pThis->Primary_ForDefenses = nullptr;
		GameDelete(pFactory);
	}

	pThis->ProducingBuildingTypeIndex = yardTypeIndex;
	pThis->AIState_1E4 = alternation;

	if (pBuildingYard && pBuildingYard->Factory)
		this->Factory_BuildingType = pBuildingYard;
}

// Observers, and players that have infiltrated it, see the cameo of what a selected Construction Yard builds. It is taken
// from the factory of the building, so lend it the one of the defense queue to get a second cameo next to the first.
void HouseExt::DrawAIDefenseCameo(BuildingClass* pConYard, Point2D location)
{
	const auto pOwner = pConYard->Owner;

	if (pConYard->Type->Factory != AbstractType::BuildingType || pOwner->IsControlledByHuman() || !GetTypeInDefenseQueue(pOwner))
		return;

	// Without a cameo, the function shows the info tip once more.
	if (!HouseClass::IsCurrentPlayerObserver() && !pConYard->DisplayProductionTo.Contains(HouseClass::CurrentPlayer))
		return;

	constexpr int CameoWidth = 60;
	constexpr int Spacing = 2;
	location.X += CameoWidth + Spacing;

	const auto pFactory = std::exchange(pConYard->Factory, pOwner->Primary_ForDefenses);
	pConYard->DrawInfoTipAndSpiedSelection(&location, &DSurface::ViewBounds);
	pConYard->Factory = pFactory;
}

DEFINE_HOOK(0x4FE3E0, HouseClass_AI_BaseConstructionUpdate_DefenseQueue, 0x5)
{
	GET(HouseClass* const, pThis, ECX);

	if (HasAIDefenseQueue(pThis) && !AIDefenseQueueTemp::ForDefenses)
		HouseExt::Fetch(pThis)->UpdateAIDefenseQueue();

	return 0;
}

// The game puts a power plant in front of a building that the AI has not enough power for, and only looks at the base
// plan again when it has been built. The defense queue does not build it, so it would add another one each time.
DEFINE_HOOK(0x4FE893, HouseClass_AI_BaseConstructionUpdate_AwaitPower, 0xA)
{
	enum { SkipPowerPlant = 0x4FE946 };

	return AIDefenseQueueTemp::AwaitsPower ? SkipPowerPlant : 0;
}

DEFINE_HOOK(0x4F9074, HouseClass_Update_PlaceAIDefense, 0x5)
{
	GET(HouseClass* const, pThis, ESI);

	if (HasAIDefenseQueue(pThis))
		HouseExt::Fetch(pThis)->PlaceAIDefense();

	return 0;
}
