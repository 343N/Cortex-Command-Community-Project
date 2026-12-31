#include "Material.h"
#include "Constants.h"

#include <algorithm>
#include <limits>

using namespace RTE;

ConcreteClassInfo(Material, Entity, 0);

void Material::Clear() {
	m_Index = 0;
	m_Priority = -1;
	m_Piling = 0;
	m_Integrity = 0.0F;
	m_Restitution = 0.0F;
	m_Friction = 0.0F;
	m_Stickiness = 0.0F;
	m_VolumeDensity = 0.0F;
	m_PixelDensity = 0.0F;
	m_GibImpulseLimitPerLiter = 0.0F;
	m_GibWoundLimitPerLiter = 0.0F;
	m_SettleMaterialIndex = 0;
	m_SpawnMaterialIndex = 0;
	m_IsScrap = false;
	m_Color.Reset();
	m_UseOwnColor = false;
	m_FGTextureFile.Reset();
	m_BGTextureFile.Reset();
	m_TerrainFGTexture = nullptr;
	m_TerrainBGTexture = nullptr;
}

int Material::Create(const Material& reference) {
	Entity::Create(reference);

	m_Index = reference.m_Index;
	m_Priority = reference.m_Priority;
	m_Piling = reference.m_Piling;
	m_Integrity = reference.m_Integrity;
	m_Restitution = reference.m_Restitution;
	m_Friction = reference.m_Friction;
	m_Stickiness = reference.m_Stickiness;
	m_VolumeDensity = reference.m_VolumeDensity;
	m_PixelDensity = reference.m_PixelDensity;
	m_GibImpulseLimitPerLiter = reference.m_GibImpulseLimitPerLiter;
	m_GibWoundLimitPerLiter = reference.m_GibWoundLimitPerLiter;
	m_SettleMaterialIndex = reference.m_SettleMaterialIndex;
	m_SpawnMaterialIndex = reference.m_SpawnMaterialIndex;
	m_IsScrap = reference.m_IsScrap;
	m_Color = reference.m_Color;
	m_UseOwnColor = reference.m_UseOwnColor;
	m_FGTextureFile = reference.m_FGTextureFile;
	m_BGTextureFile = reference.m_BGTextureFile;
	m_TerrainFGTexture = reference.m_TerrainFGTexture;
	m_TerrainBGTexture = reference.m_TerrainBGTexture;

	return 0;
}

int Material::ReadProperty(const std::string_view& propName, Reader& reader) {
	StartPropertyList(return Entity::ReadProperty(propName, reader));

	MatchProperty("Index", {
		// TODO: Check for index collisions here
		reader >> m_Index;
	});
	MatchProperty("Priority", { reader >> m_Priority; });
	MatchProperty("Piling", { reader >> m_Piling; });
	MatchForwards("Integrity") MatchProperty("StructuralIntegrity", {
		reader >> m_Integrity;
		m_Integrity = (m_Integrity == -1.0F) ? std::numeric_limits<float>::max() : m_Integrity;
	});
	MatchForwards("Restitution") MatchProperty("Bounce", { reader >> m_Restitution; });
	MatchProperty("Friction", { reader >> m_Friction; });
	MatchProperty("Stickiness", { reader >> m_Stickiness; });
	MatchProperty("DensityKGPerVolumeL", {
		reader >> m_VolumeDensity;
		// Overrides the pixel density
		m_PixelDensity = m_VolumeDensity * c_LPP;
	});
	MatchProperty("DensityKGPerPixel", {
		reader >> m_PixelDensity;
		// Overrides the volume density
		m_VolumeDensity = m_PixelDensity * c_PPL;
	});
	MatchProperty("GibImpulseLimitPerVolumeL", { reader >> m_GibImpulseLimitPerLiter; });
	MatchProperty("GibWoundLimitPerVolumeL", { reader >> m_GibWoundLimitPerLiter; });
	MatchProperty("SettleMaterial", { reader >> m_SettleMaterialIndex; });
	MatchForwards("SpawnMaterial") MatchProperty("TransformsInto", { reader >> m_SpawnMaterialIndex; });
	MatchProperty("IsScrap", { reader >> m_IsScrap; });
	MatchProperty("Color", { reader >> m_Color; });
	MatchProperty("UseOwnColor", { reader >> m_UseOwnColor; });
	MatchProperty("FGTextureFile", {
		reader >> m_FGTextureFile;
		m_TerrainFGTexture = m_FGTextureFile.GetAsBitmap();
	});
	MatchProperty("BGTextureFile", {
		reader >> m_BGTextureFile;
		m_TerrainBGTexture = m_BGTextureFile.GetAsBitmap();
	});

	EndPropertyList;
}

bool Material::HasIdenticalProperties(const Material& other, bool sameDataModule) const {
	if (sameDataModule) {
		if (m_SettleMaterialIndex != other.m_SettleMaterialIndex || m_SpawnMaterialIndex != other.m_SpawnMaterialIndex) {
			return false;
		}
	} else if (m_SettleMaterialIndex != 0 || m_SpawnMaterialIndex != 0 || other.m_SettleMaterialIndex != 0 || other.m_SpawnMaterialIndex != 0) {
		return false;
	}
	return m_Priority == other.m_Priority && m_Piling == other.m_Piling && m_Integrity == other.m_Integrity && m_Restitution == other.m_Restitution && m_Friction == other.m_Friction && m_Stickiness == other.m_Stickiness &&
	       m_VolumeDensity == other.m_VolumeDensity && m_PixelDensity == other.m_PixelDensity && m_GibImpulseLimitPerLiter == other.m_GibImpulseLimitPerLiter && m_GibWoundLimitPerLiter == other.m_GibWoundLimitPerLiter &&
	       m_IsScrap == other.m_IsScrap && m_UseOwnColor == other.m_UseOwnColor && m_Color.GetIndex() == other.m_Color.GetIndex() && m_Color.GetR() == other.m_Color.GetR() && m_Color.GetG() == other.m_Color.GetG() &&
	       m_Color.GetB() == other.m_Color.GetB() && m_FGTextureFile.GetDataPath() == other.m_FGTextureFile.GetDataPath() && m_BGTextureFile.GetDataPath() == other.m_BGTextureFile.GetDataPath();
}

float Material::GetPhysicalDifference(const Material& other) const {
	// Integrity and density can span several orders of magnitude, so compare
	// them on a logarithmic scale. Unbreakable (infinite integrity) materials
	// are capped so they still compare sensibly.
	auto logarithmicDifference = [](float lhs, float rhs) {
		constexpr float maxComparedValue = 1.0E6F;
		return std::abs(std::log1p(std::clamp(lhs, 0.0F, maxComparedValue)) - std::log1p(std::clamp(rhs, 0.0F, maxComparedValue)));
	};
	const bool unbreakable = m_Integrity == std::numeric_limits<float>::max();
	const bool otherUnbreakable = other.m_Integrity == std::numeric_limits<float>::max();

	float difference = 0.0F;
	// Never substitute an unbreakable material for a breakable one or vice
	// versa unless there's no other option, since that drastically changes how
	// terrain behaves.
	difference += (unbreakable != otherUnbreakable) ? 100.0F : 0.0F;
	difference += logarithmicDifference(m_Integrity, other.m_Integrity) * 2.0F;
	difference += logarithmicDifference(m_VolumeDensity, other.m_VolumeDensity) * 2.0F;
	difference += std::abs(m_Restitution - other.m_Restitution);
	difference += std::abs(m_Friction - other.m_Friction);
	difference += std::abs(m_Stickiness - other.m_Stickiness);
	difference += (m_IsScrap != other.m_IsScrap) ? 1.0F : 0.0F;
	return difference;
}

void Material::ApplyMaterialMappings(const std::array<unsigned char, c_PaletteEntriesNumber>& materialMappings) {
	if (m_SettleMaterialIndex != 0 && materialMappings[m_SettleMaterialIndex] != 0) {
		m_SettleMaterialIndex = materialMappings[m_SettleMaterialIndex];
	}
	if (m_SpawnMaterialIndex != 0 && materialMappings[m_SpawnMaterialIndex] != 0) {
		m_SpawnMaterialIndex = materialMappings[m_SpawnMaterialIndex];
	}
}

int Material::Save(Writer& writer) const {
	Entity::Save(writer);
	// Materials should never be altered, so no point in saving additional properties when it's a copy
	if (m_IsOriginalPreset) {
		writer.NewPropertyWithValue("Priority", m_Priority);
		writer.NewPropertyWithValue("Piling", m_Piling);
		writer.NewPropertyWithValue("StructuralIntegrity", m_Integrity);
		writer.NewPropertyWithValue("Restitution", m_Restitution);
		writer.NewPropertyWithValue("Friction", m_Friction);
		writer.NewPropertyWithValue("Stickiness", m_Stickiness);
		writer.NewPropertyWithValue("DensityKGPerVolumeL", m_VolumeDensity);
		writer.NewPropertyWithValue("GibImpulseLimitPerVolumeL", m_GibImpulseLimitPerLiter);
		writer.NewPropertyWithValue("GibWoundLimitPerVolumeL", m_GibWoundLimitPerLiter);
		writer.NewPropertyWithValue("SettleMaterial", m_SettleMaterialIndex);
		writer.NewPropertyWithValue("SpawnMaterial", m_SpawnMaterialIndex);
		writer.NewPropertyWithValue("IsScrap", m_IsScrap);
		writer.NewPropertyWithValue("Color", m_Color);
		writer.NewPropertyWithValue("UseOwnColor", m_UseOwnColor);
		writer.NewPropertyWithValue("FGTextureFile", m_FGTextureFile);
		writer.NewPropertyWithValue("BGTextureFile", m_BGTextureFile);
	}
	return 0;
}
