/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Included by the Wine adapter. Presentation geometry only: the renderer owns
 * drawableSize, format, device and pacing. No texture/copy/command is created.
 * All access occurs on Wine's Cocoa main thread.
 */
static NSHashTable *rwh_standalone_geometry_layers;
static CGSize rwh_standalone_geometry_size;
static BOOL rwh_standalone_geometry_known;
static BOOL rwh_standalone_geometry_apply(CGSize size)
{
    if (!isfinite(size.width) || !isfinite(size.height) || size.width<1 || size.height<1 ||
        size.width>16384 || size.height>16384) return NO;
    rwh_standalone_geometry_size=size;rwh_standalone_geometry_known=YES;
    [CATransaction begin];[CATransaction setDisableActions:YES];
    for (CAMetalLayer *layer in rwh_standalone_geometry_layers)
    {
        layer.anchorPoint=CGPointZero;layer.position=CGPointZero;
        layer.bounds=CGRectMake(0,0,size.width,size.height);
    }
    [CATransaction commit];[CATransaction flush];
    return YES;
}
static void rwh_standalone_geometry_register(CAMetalLayer *layer)
{
    if (!layer) return;
    if (!rwh_standalone_geometry_layers)
        rwh_standalone_geometry_layers=[[NSHashTable weakObjectsHashTable] retain];
    [rwh_standalone_geometry_layers addObject:layer];
    if (rwh_standalone_geometry_known) rwh_standalone_geometry_apply(rwh_standalone_geometry_size);
}
