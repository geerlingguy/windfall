// SPDX-License-Identifier: MIT
/* Part of MalumAppMetal.m: MTLRasterizationRateMap (malum_app_rates.h). A pass with one draws everything once for each part of the
 * target that is as coarse as itself (MA_RATES). */
typedef struct { float x, y; } MTLSamplePosition;
@interface MalumAppRateMap : MalumAppObject { @public struct rate_map *_map; float _least; } @end
static struct rate_map *app_rate_make(id desc);
@implementation MalumAppRateMap
- (const char *)protocols { return "MTLRasterizationRateMap"; }
- (void)dealloc { free(_map); [super dealloc]; }
- (float)minFactor { return _least; }
- (void)resetUsingDescriptor:(id)d { /* its label stays */
    struct rate_map *map = app_rate_make(d);
    if (!map) return;
    free(_map);
    _map = map;
    _least = app_f(d, "minFactor", 0);
}
- (NSUInteger)layerCount { return _map->layers; }
- (MTLSize)screenSize { return (MTLSize){_map->pixels[0], _map->pixels[1], 0}; }
- (MTLSize)physicalGranularity { return (MTLSize){RATE_TILE, RATE_TILE, 0}; }
- (MTLSize)physicalSizeForLayer:(NSUInteger)l {
    if (l >= _map->layers) return (MTLSize){0, 0, 0};
    return (MTLSize){_map->across[l].texels, _map->down.texels, 0};
}
- (MTLSizeAndAlign)parameterBufferSizeAndAlign { return (MTLSizeAndAlign){sizeof _map->words, 4}; }
- (void)copyParameterDataToBuffer:(id)b offset:(NSUInteger)o {
    if (b && o <= [b length] && [b length] - o >= sizeof _map->words && [b contents]) memcpy((char *)[b contents] + o, _map->words, sizeof _map->words);
}
- (MTLSamplePosition)mapScreenToPhysicalCoordinates:(MTLSamplePosition)c forLayer:(NSUInteger)l {
    l = !_map->layers ? 0 : l < _map->layers ? l : _map->layers - 1;
    return (MTLSamplePosition){rate_to_physical(_map->words + RATE_ACROSS_TO_PHYSICAL + l * 2 * RATE_ENTRIES, _map->pixels[0], c.x),
                                 rate_to_physical(_map->words + RATE_DOWN_TO_PHYSICAL, _map->pixels[1], c.y)};
}
- (MTLSamplePosition)mapPhysicalToScreenCoordinates:(MTLSamplePosition)c forLayer:(NSUInteger)l {
    l = !_map->layers ? 0 : l < _map->layers ? l : _map->layers - 1;
    return (MTLSamplePosition){rate_to_screen(_map->words + RATE_ACROSS_TO_SCREEN + l * 2 * RATE_ENTRIES, _map->across[l].texels, c.x),
                                 rate_to_screen(_map->words + RATE_DOWN_TO_SCREEN, _map->down.texels, c.y)};
}
@end

/* MTLRasterizationRateMapDescriptor and MTLRasterizationRateLayerDescriptor */
@protocol MalumRateDescriptor
- (id)layerAtIndex:(NSUInteger)i;
- (const float *)horizontalSampleStorage;
- (const float *)verticalSampleStorage;
@end
static struct rate_map *app_rate_make(id desc) {
    const MTLSize screen = [desc screenSize];
    const NSUInteger layers = app_u(desc, "layerCount", 0);
    if (!desc || layers > RATE_LAYERS || !screen.width || !screen.height || screen.width > RATE_SCREEN || screen.height > RATE_SCREEN) {
        app_log("app: no rasterization rate map of %lu layers for %lu x %lu", (unsigned long)layers, (unsigned long)screen.width,
                (unsigned long)screen.height);
        return NULL;
    }
    struct rate_samples s[RATE_LAYERS][2] = {{{0}}};
    for (NSUInteger l = 0; l < layers; l++) {
        id layer = [(id<MalumRateDescriptor>)desc layerAtIndex:l];
        const MTLSize n = ((MTLSize (*)(id, SEL))objc_msgSend)(layer, sel_registerName("sampleCount"));
        s[l][0] = (struct rate_samples){[(id<MalumRateDescriptor>)layer horizontalSampleStorage], (uint32_t)n.width};
        s[l][1] = (struct rate_samples){[(id<MalumRateDescriptor>)layer verticalSampleStorage], (uint32_t)n.height};
        if (!s[l][0].quality) s[l][0].count = 0;
        if (!s[l][1].quality) s[l][1].count = 0;
    }
    struct rate_map *map = malloc(sizeof *map);
    if (!map) return NULL;
    rate_map_make(map, (const struct rate_samples(*)[2])s, (uint32_t)layers, (uint32_t)screen.width, (uint32_t)screen.height);
    return map;
}
static id app_rate_map(MalumAppDevice *dev, id desc) {
    struct rate_map *map = app_rate_make(desc);
    if (!map) return nil;
    MalumAppRateMap *m = [[MalumAppRateMap alloc] init];
    m->_device = dev;
    m->_label = [app_o(desc, "label") copy];
    m->_map = map;
    m->_least = app_f(desc, "minFactor", 0);
    return m;
}
