/* rampart-graphicsmagick: the GraphicsMagick functions it uses
   copyright (c) 2027 Aaron Flin
   Released under MIT license */

/* The GraphicsMagick functions rampart-graphicsmagick uses.

   The module does not link GraphicsMagick.  It opens a library when it is
   first used (the system's, else the one built from extern/graphicsmagick)
   and looks these up in it.  The names below then call through that table.

   This list is also what extern/graphicsmagick/CMakeLists.txt exports from
   the library it builds: a function the module calls must be added in both
   places here, as an RP_GM_FN() line and as a #define. */

#ifndef RP_GRAPHICSMAGICK_LIB_H
#define RP_GRAPHICSMAGICK_LIB_H

#define RP_GM_FUNCTIONS \
    RP_GM_FN(AcquireImagePixels) \
    RP_GM_FN(AllocateImageProfileIterator) \
    RP_GM_FN(CloneImageList) \
    RP_GM_FN(CompositeOperatorToString) \
    RP_GM_FN(CompressionTypeToString) \
    RP_GM_FN(DeallocateImageProfileIterator) \
    RP_GM_FN(DestroyExceptionInfo) \
    RP_GM_FN(DestroyMagick) \
    RP_GM_FN(DestroyMagickWand) \
    RP_GM_FN(GetBlobSize) \
    RP_GM_FN(GetColorTuple) \
    RP_GM_FN(GetElapsedTime) \
    RP_GM_FN(GetExceptionInfo) \
    RP_GM_FN(GetImageAttribute) \
    RP_GM_FN(GetImageChannelDepth) \
    RP_GM_FN(GetImageProfile) \
    RP_GM_FN(GetImageStatistics) \
    RP_GM_FN(GetImageType) \
    RP_GM_FN(GetMagickInfo) \
    RP_GM_FN(GetMagickVersion) \
    RP_GM_FN(GetTimerInfo) \
    RP_GM_FN(GetTimerResolution) \
    RP_GM_FN(GetUserTime) \
    RP_GM_FN(InitializeMagick) \
    RP_GM_FN(LocaleCompare) \
    RP_GM_FN(LocaleNCompare) \
    RP_GM_FN(MagickCoalesceImages) \
    RP_GM_FN(MagickGetException) \
    RP_GM_FN(MagickGetImageIndex) \
    RP_GM_FN(MagickGetQuantumDepth) \
    RP_GM_FN(MagickReadImage) \
    RP_GM_FN(MagickReadImageBlob) \
    RP_GM_FN(MagickSetImageFormat) \
    RP_GM_FN(MagickSetImageIndex) \
    RP_GM_FN(MagickWriteImage) \
    RP_GM_FN(MagickWriteImageBlob) \
    RP_GM_FN(MagickWriteImages) \
    RP_GM_FN(MogrifyImageCommand) \
    RP_GM_FN(MogrifyImages) \
    RP_GM_FN(NewMagickWand) \
    RP_GM_FN(NextImageProfile) \
    RP_GM_FN(OrientationTypeToString) \
    RP_GM_FN(QueryColorname) \
    RP_GM_FN(UnregisterMagickInfo) \
    /* end */

/* one pointer for each, in the order of the list */
struct rp_gm_functions
{
#define RP_GM_FN(name) __typeof__(name) *name;
    RP_GM_FUNCTIONS
#undef RP_GM_FN
};

extern struct rp_gm_functions rp_gmf;

#define AcquireImagePixels rp_gmf.AcquireImagePixels
#define AllocateImageProfileIterator rp_gmf.AllocateImageProfileIterator
#define CloneImageList rp_gmf.CloneImageList
#define CompositeOperatorToString rp_gmf.CompositeOperatorToString
#define CompressionTypeToString rp_gmf.CompressionTypeToString
#define DeallocateImageProfileIterator rp_gmf.DeallocateImageProfileIterator
#define DestroyExceptionInfo rp_gmf.DestroyExceptionInfo
#define DestroyMagick rp_gmf.DestroyMagick
#define DestroyMagickWand rp_gmf.DestroyMagickWand
#define GetBlobSize rp_gmf.GetBlobSize
#define GetColorTuple rp_gmf.GetColorTuple
#define GetElapsedTime rp_gmf.GetElapsedTime
#define GetExceptionInfo rp_gmf.GetExceptionInfo
#define GetImageAttribute rp_gmf.GetImageAttribute
#define GetImageChannelDepth rp_gmf.GetImageChannelDepth
#define GetImageProfile rp_gmf.GetImageProfile
#define GetImageStatistics rp_gmf.GetImageStatistics
#define GetImageType rp_gmf.GetImageType
#define GetMagickInfo rp_gmf.GetMagickInfo
#define GetMagickVersion rp_gmf.GetMagickVersion
#define GetTimerInfo rp_gmf.GetTimerInfo
#define GetTimerResolution rp_gmf.GetTimerResolution
#define GetUserTime rp_gmf.GetUserTime
#define InitializeMagick rp_gmf.InitializeMagick
#define LocaleCompare rp_gmf.LocaleCompare
#define LocaleNCompare rp_gmf.LocaleNCompare
#define MagickCoalesceImages rp_gmf.MagickCoalesceImages
#define MagickGetException rp_gmf.MagickGetException
#define MagickGetImageIndex rp_gmf.MagickGetImageIndex
#define MagickGetQuantumDepth rp_gmf.MagickGetQuantumDepth
#define MagickReadImage rp_gmf.MagickReadImage
#define MagickReadImageBlob rp_gmf.MagickReadImageBlob
#define MagickSetImageFormat rp_gmf.MagickSetImageFormat
#define MagickSetImageIndex rp_gmf.MagickSetImageIndex
#define MagickWriteImage rp_gmf.MagickWriteImage
#define MagickWriteImageBlob rp_gmf.MagickWriteImageBlob
#define MagickWriteImages rp_gmf.MagickWriteImages
#define MogrifyImageCommand rp_gmf.MogrifyImageCommand
#define MogrifyImages rp_gmf.MogrifyImages
#define NewMagickWand rp_gmf.NewMagickWand
#define NextImageProfile rp_gmf.NextImageProfile
#define OrientationTypeToString rp_gmf.OrientationTypeToString
#define QueryColorname rp_gmf.QueryColorname
#define UnregisterMagickInfo rp_gmf.UnregisterMagickInfo

#endif /* RP_GRAPHICSMAGICK_LIB_H */
