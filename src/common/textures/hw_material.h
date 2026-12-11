
#ifndef __GL_MATERIAL_H
#define __GL_MATERIAL_H

#include "m_fixed.h"
#include "textures.h"

struct FRemapTable;
class IHardwareTexture;
class DFrameBuffer;

struct MaterialLayerInfo
{
	FTexture* layerTexture;
	int scaleFlags;
	int clampflags;
};

//===========================================================================
// 
// this is the material class for OpenGL. 
//
//===========================================================================

class FMaterial
{
	private:
	TArray<MaterialLayerInfo> mTextureLayers; // the only layers allowed to scale are the brightmap and the glowmap.
	int mShaderIndex;
	int mLayerFlags = 0;
	int mScaleFlags;
	int mDevice = 0;

public:
	static void SetLayerCallback(IHardwareTexture* (*layercallback)(int layer, int translation));

	FGameTexture *sourcetex;	// the owning texture. 

	// `device` picks which of the texture's material slots this one registers in (see
	// FGameTexture::MaterialSlot): 0 for the primary, 1 for a dual-GPU peer's own material.
	// a peer material must never land in the primary's slot - it would replace the
	// primary's, and leave a dangling pointer behind once the peer's copy is deleted.
	FMaterial(FGameTexture *tex, int scaleflags, int device = 0);
	virtual ~FMaterial();
	int GetLayerFlags() const { return mLayerFlags; }
	int GetShaderIndex() const { return mShaderIndex; }
	int GetScaleFlags() const { return mScaleFlags; }
	virtual void DeleteDescriptors() { }
	FVector2 GetDetailScale() const
	{
		return sourcetex->GetDetailScale();
	}

	FGameTexture* Source() const
	{
		return sourcetex;
	}

	void ClearLayers()
	{
		mTextureLayers.Resize(1);
	}

	void AddTextureLayer(FTexture *tex, bool allowscale)
	{
		mTextureLayers.Push({ tex, allowscale });
	}

	int NumLayers() const
	{
		return mTextureLayers.Size();
	}

	// device: which device's copy of the layer's hardware texture to fetch - see
	// FHardwareTextureContainer::MAX_DEVICES. defaults to 0 (the primary) for every
	// existing single-device caller; only a peer-aware caller needs to pass 1.
	IHardwareTexture *GetLayer(int i, int translation, MaterialLayerInfo **pLayer = nullptr, int device = 0) const;


	// fb picks the device (and so the slot) the material belongs to; null means the
	// global screen, i.e. the primary.
	static FMaterial *ValidateTexture(FGameTexture * tex, int scaleflags, bool create = true, DFrameBuffer *fb = nullptr);
	const TArray<MaterialLayerInfo> &GetLayerArray() const
	{
		return mTextureLayers;
	}
};

#endif


