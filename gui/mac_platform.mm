#import <AppKit/AppKit.h>

#include <cstring>

#include "app_icon.h"

extern "C" void setMacDockIcon(){
	@autoreleasepool {
		[NSApplication sharedApplication];
		NSBitmapImageRep* bitmap = [[NSBitmapImageRep alloc]
			initWithBitmapDataPlanes:NULL
			pixelsWide:kAppIcon64Size
			pixelsHigh:kAppIcon64Size
			bitsPerSample:8
			samplesPerPixel:4
			hasAlpha:YES
			isPlanar:NO
			colorSpaceName:NSDeviceRGBColorSpace
			bitmapFormat:NSBitmapFormatAlphaNonpremultiplied
			bytesPerRow:kAppIcon64Size * 4
			bitsPerPixel:32];
		if(bitmap == nil){
			return;
		}
		std::memcpy([bitmap bitmapData], kAppIcon64Pixels, sizeof(kAppIcon64Pixels));
		NSImage* image = [[NSImage alloc] initWithSize:NSMakeSize(kAppIcon64Size, kAppIcon64Size)];
		[image addRepresentation:bitmap];
		[NSApp setApplicationIconImage:image];
		[image release];
		[bitmap release];
	}
}

//Opens the standard file picker, returns 1 when a file was chosen, 0 when cancelled
extern "C" int chooseMacMidiFile(const char* folder, char* selected, size_t selectedSize){
	@autoreleasepool {
		NSOpenPanel* panel = [NSOpenPanel openPanel];
		panel.title = @"Choose a MIDI file";
		panel.canChooseFiles = YES;
		panel.canChooseDirectories = NO;
		panel.allowsMultipleSelection = NO;
		panel.allowedFileTypes = @[@"mid", @"midi"];
		if(folder != NULL && folder[0] != '\0'){
			panel.directoryURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:folder] isDirectory:YES];
		}
		if([panel runModal] != NSModalResponseOK){
			return 0;
		}
		const char* path = panel.URL.path.UTF8String;
		if(path == NULL || std::strlen(path) >= selectedSize){
			return 0;
		}
		std::strcpy(selected, path);
		return 1;
	}
}
