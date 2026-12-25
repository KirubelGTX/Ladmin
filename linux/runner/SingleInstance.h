// SingleInstance.h — declares the "is another ladmin alive?" check from SingleInstance.cc.
#pragma once

// OtherCopyAlive — true if "pidof ladmin" shows a pid that isn't mine; defined in SingleInstance.cc.
bool OtherCopyAlive();
