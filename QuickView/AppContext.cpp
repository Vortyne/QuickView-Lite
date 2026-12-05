#include "pch.h"
#include "AppContext.h"

AppContext& AppContext::GetInstance() {
    static AppContext instance;
    return instance;
}
