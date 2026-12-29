#undef assert
#ifdef NDEBUG
#define assert(x) ((void)0)
#else
void __zoria_assert(const char* expr, const char* file, int line);
#define assert(x) ((x) ? (void)0 : __zoria_assert(#x, __FILE__, __LINE__))
#endif
