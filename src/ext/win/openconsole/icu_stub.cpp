// Trial: ICU stubs. Windows' icu.dll exists only from Windows 10 1903, and the console host uses ICU
// for regex search and URL/emoji detection only. Every entry point reports U_UNSUPPORTED_ERROR.
#include <icu.h>

extern "C" {
UText* U_EXPORT2 utext_setup(UText*, int32_t, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; return nullptr; }
UText* U_EXPORT2 utext_close(UText* ut) { return ut; }
URegularExpression* U_EXPORT2 uregex_open(const UChar*, int32_t, uint32_t, UParseError*, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; return nullptr; }
void U_EXPORT2 uregex_close(URegularExpression*) {}
void U_EXPORT2 uregex_setUText(URegularExpression*, UText*, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; }
void U_EXPORT2 uregex_setTimeLimit(URegularExpression*, int32_t, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; }
void U_EXPORT2 uregex_setStackLimit(URegularExpression*, int32_t, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; }
UBool U_EXPORT2 uregex_find(URegularExpression*, int32_t, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; return 0; }
UBool U_EXPORT2 uregex_findNext(URegularExpression*, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; return 0; }
int64_t U_EXPORT2 uregex_start64(URegularExpression*, int32_t, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; return -1; }
int64_t U_EXPORT2 uregex_end64(URegularExpression*, int32_t, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; return -1; }
UBreakIterator* U_EXPORT2 ubrk_open(UBreakIteratorType, const char*, const UChar*, int32_t, UErrorCode* status) { *status = U_UNSUPPORTED_ERROR; return nullptr; }
int32_t U_EXPORT2 ubrk_next(UBreakIterator*) { return UBRK_DONE; }
void U_EXPORT2 ubrk_close(UBreakIterator*) {}
}
