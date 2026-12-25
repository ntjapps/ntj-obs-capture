#include "activity.hpp"

#import <Foundation/Foundation.h>

namespace ntj {
namespace platform {

Activity::Activity(const char *reason)
{
	@autoreleasepool {
		id activity = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical
									   reason:@(reason)];
		token_ = CFBridgingRetain(activity);
	}
}

Activity::~Activity()
{
	@autoreleasepool {
		if (token_)
			[NSProcessInfo.processInfo endActivity:CFBridgingRelease(token_)];
	}
}

} // namespace platform
} // namespace ntj
