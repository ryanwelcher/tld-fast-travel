// Public API between the addon host and addons.
//
// An addon is a dylib in AddonHost/addons/ that exports:
//   int  tld_addon_load(const TldHost *host);   // required, return 0 on success
//   void tld_addon_update(void);                // optional, called once per frame
//   void tld_addon_late_update(void);           // optional, once per frame after every Update, before the interface is drawn
//   void tld_addon_unload(void);                // optional, called before a rebuilt copy of the addon replaces this one
//
// Both run on the game's main thread, so they may call into the game freely.
// There are no generated C# bindings: game code is reached by name.
#ifndef TLD_HOST_H
#define TLD_HOST_H

#include <stdbool.h>
#include <stdint.h>

#define TLD_HOST_API_VERSION 1

// Opaque IL2CPP handles.
typedef void TldClass;
typedef void TldMethod;
typedef void TldField;
typedef void TldObject;

typedef struct TldVec3 { float x, y, z; } TldVec3;
typedef struct TldQuat { float x, y, z, w; } TldQuat;

typedef struct TldHost {
    int api_version;

    // Writes a line to AddonHost/logs/host.log.
    void (*log)(const char *fmt, ...);

    // Class lookup. Pass assembly NULL to search every assembly
    // ("Assembly-CSharp.dll" holds most game code). ns "" for no namespace.
    TldClass *(*find_class)(const char *assembly, const char *ns, const char *name);
    // argc -1 matches any parameter count (first match wins).
    TldMethod *(*find_method)(TldClass *klass, const char *name, int argc);
    TldField *(*find_field)(TldClass *klass, const char *name);

    // Calls a method. obj is NULL for static methods. args is an array of
    // pointers: reference types pass the object pointer itself, value types
    // pass a pointer to the raw value. Returns the result (value types come
    // back boxed, see unbox). A managed exception is logged and yields NULL;
    // *threw is set when threw is not NULL.
    TldObject *(*invoke)(TldMethod *method, TldObject *obj, void **args, bool *threw);
    void *(*unbox)(TldObject *boxed);

    // Field access. Getters copy the value into out (for reference types
    // that is the object pointer). Setters take a pointer to the value for
    // value types, and the object pointer itself for reference types.
    void (*get_static)(TldField *field, void *out);
    void (*set_static)(TldField *field, void *value);
    void (*get_field)(TldObject *obj, TldField *field, void *out);
    void (*set_field)(TldObject *obj, TldField *field, void *value);

    TldObject *(*new_string)(const char *utf8);
    // Returns a malloc'd UTF-8 copy (caller frees), or NULL.
    char *(*string_utf8)(TldObject *il2cpp_string);

    // UnityEngine.KeyCode values, e.g. F7 = 288. True on the frame it goes down.
    bool (*key_down)(int keycode);

    // Escape hatches.
    void *(*resolve_icall)(const char *name);
    void *(*il2cpp_symbol)(const char *name);

    // Writes the methods and fields of a class to AddonHost/dumps/<name>.txt.
    void (*dump_class)(TldClass *klass);

    // Absolute path of the AddonHost folder.
    const char *(*host_dir)(void);

    // Picks one overload by its parameter types: a comma-separated list of
    // full type names, e.g. "System.String,System.Boolean". "" for none.
    TldMethod *(*find_method_sig)(TldClass *klass, const char *name, const char *param_types);
    // The System.Type object for a class, for APIs that take a Type.
    TldObject *(*type_object)(TldClass *klass);
} TldHost;

#endif
