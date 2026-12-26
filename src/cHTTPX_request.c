/*
 * Copyright (c) 2026 netcorelink
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "cHTTPX_request.h"

#include "cHTTPX_crosspltm.h"
#include "internal_logger.h"
#include "cHTTPX_headers.h"
#include "cHTTPX_response.h"
#include "cHTTPX_http.h"

#include <cjson/cJSON.h>

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>

#define CHTTPX_CLEANUP_BLOCK_CAPACITY 32
#define CHTTPX_CONTEXT_BUCKET_COUNT 32
#define CHTTPX_POOL_SLOTS 32
#define CHTTPX_POOL_BLOCKS 4

/** One deferred cleanup callback registered on a request. */
typedef struct
{
    void* resource;
    chttpx_cleanup_fn cleanup_fn;
} chttpx_cleanup_entry_t;

/** The newest block and its last entry are cleaned up first. */
typedef struct chttpx_cleanup_block
{
    struct chttpx_cleanup_block* next;
    size_t used;
    chttpx_cleanup_entry_t entries[CHTTPX_CLEANUP_BLOCK_CAPACITY];
} chttpx_cleanup_block_t;

/**
 * Store whole malloc allocations so cHTTPX_Detach can hand the same pointer
 * to the caller for free(). Only the deferred callback knows its size class.
 */
typedef enum
{
    POOL_SMALL,
    POOL_MEDIUM,
    POOL_CLEANUP,
    POOL_CLASSES
} chttpx_pool_class_t;

static const size_t pool_sizes[POOL_CLASSES] = {
    [POOL_SMALL] = 32,
    [POOL_MEDIUM] = 128,
    [POOL_CLEANUP] = sizeof(chttpx_cleanup_block_t),
};

typedef struct
{
    size_t count;
    void* slots[CHTTPX_POOL_SLOTS];
} chttpx_pool_bin_t;

static pthread_once_t pool_once = PTHREAD_ONCE_INIT;
static pthread_key_t pool_key;
static bool pool_ready;
static _Thread_local chttpx_pool_bin_t* thread_bins;

/** Named context bucket entry in the request hash table. */
typedef struct chttpx_context_entry
{
    void* value;
    chttpx_context_free_fn cleanup_fn;
    struct chttpx_context_entry* next;
    char name[];
} chttpx_context_entry_t;

/** Open hash table of named request contexts. */
typedef struct
{
    chttpx_context_entry_t* buckets[CHTTPX_CONTEXT_BUCKET_COUNT];
} chttpx_context_table_t;

/**
 * Hash a short request-scoped lookup key with FNV-1a.
 *
 * @param value Null-terminated key.
 * @return Stable 64-bit hash value.
 */
static uint64_t request_hash_string(const char* value)
{
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char* p = (const unsigned char*)value; *p; ++p)
    {
        hash ^= (uint64_t)*p;
        hash *= 1099511628211ULL;
    }
    return hash;
}

static void destroy_pool(void* data)
{
    chttpx_pool_bin_t* bins = data;
    thread_bins = NULL;

    for (size_t i = 0; i < POOL_CLASSES; ++i)
        while (bins[i].count)
            free(bins[i].slots[--bins[i].count]);

    free(bins);
}

static void create_pool_key(void)
{
    pool_ready = pthread_key_create(&pool_key, destroy_pool) == 0;
}

/* A request may be cleaned up on a different thread. Only the current
 * thread's cache is touched, and a missing cache falls back to malloc/free. */
static chttpx_pool_bin_t* pool_bin(chttpx_pool_class_t kind)
{
    if (thread_bins)
        return &thread_bins[kind];

    pthread_once(&pool_once, create_pool_key);
    if (!pool_ready)
        return NULL;

    chttpx_pool_bin_t* bins = calloc(POOL_CLASSES, sizeof(*bins));
    if (!bins)
        return NULL;

    if (pthread_setspecific(pool_key, bins) != 0)
    {
        free(bins);
        return NULL;
    }

    thread_bins = bins;
    return &bins[kind];
}

static void* pool_take(chttpx_pool_class_t kind)
{
    chttpx_pool_bin_t* bin = pool_bin(kind);
    if (bin && bin->count)
        return bin->slots[--bin->count];

    return malloc(pool_sizes[kind]);
}

static void pool_return(chttpx_pool_class_t kind, void* memory)
{
    chttpx_pool_bin_t* bin = pool_bin(kind);
    size_t slots = kind == POOL_CLEANUP ? CHTTPX_POOL_BLOCKS : CHTTPX_POOL_SLOTS;
    if (bin && bin->count < slots)
        bin->slots[bin->count++] = memory;
    else
        free(memory);
}

static void release_small(void* memory)
{
    pool_return(POOL_SMALL, memory);
}

static void release_medium(void* memory)
{
    pool_return(POOL_MEDIUM, memory);
}

/**
 * Return the named-context hash table, creating it on first use when requested.
 *
 * @param req Current request.
 * @param create Non-zero to allocate the table when absent.
 * @return Context table or NULL.
 */
static chttpx_context_table_t* context_table(chttpx_request_t* req, int create)
{
    if (!req)
        return NULL;

    chttpx_context_table_t* table = req->_contexts;
    if (!table && create)
    {
        table = calloc(1, sizeof(*table));
        if (!table)
            return NULL;
        req->_contexts = table;
    }
    return table;
}

static void* request_memory(chttpx_request_t* req, size_t size, bool zero)
{
    void* memory;
    chttpx_cleanup_fn release;

    if (size <= pool_sizes[POOL_SMALL])
    {
        memory = pool_take(POOL_SMALL);
        release = release_small;
    }
    else if (size <= pool_sizes[POOL_MEDIUM])
    {
        memory = pool_take(POOL_MEDIUM);
        release = release_medium;
    }
    else
    {
        memory = zero ? calloc(1, size) : malloc(size);
        release = free;
    }

    if (!memory)
    {
        STDERROR("memory allocation failed: request alloc size=%zu", size);
        return NULL;
    }

    if (cHTTPX_Defer(req, memory, release) != 0)
    {
        STDERROR("request defer registration failed size=%zu", size);
        free(memory);
        return NULL;
    }

    if (zero && size <= pool_sizes[POOL_MEDIUM])
        memset(memory, 0, size);

    return memory;
}

/** Allocate zero-initialized memory owned by the current request. */
void* cHTTPX_Alloc(chttpx_request_t* req, size_t size)
{
    if (!req || !size)
        return NULL;

    return request_memory(req, size, true);
}

/**
 * Duplicate a string into request-owned memory.
 *
 * @param req Current HTTP request.
 * @param str Null-terminated source string.
 * @return Request-owned copy or NULL on failure.
 */
char* cHTTPX_Strdup(chttpx_request_t* req, const char* str)
{
    if (!req || !str)
        return NULL;

    size_t size = strlen(str) + 1;
    char* copy = request_memory(req, size, false);
    if (copy)
        memcpy(copy, str, size);

    return copy;
}

/**
 * Register an arbitrary resource for cleanup at the end of the request.
 *
 * @param req Current HTTP request.
 * @param resource Resource passed to cleanup_fn.
 * @param cleanup_fn Function that releases resource.
 * @return 0 on success, -1 on invalid input or allocation failure.
 */
int cHTTPX_Defer(chttpx_request_t* req, void* resource, chttpx_cleanup_fn cleanup_fn)
{
    if (!req || !resource || !cleanup_fn)
        return -1;

    chttpx_cleanup_block_t* block = req->_cleanup_entries;
    if (!block || block->used == CHTTPX_CLEANUP_BLOCK_CAPACITY)
    {
        block = pool_take(POOL_CLEANUP);
        if (!block)
            return -1;

        block->used = 0;
        block->next = req->_cleanup_entries;
        req->_cleanup_entries = block;
    }

    block->entries[block->used++] = (chttpx_cleanup_entry_t){resource, cleanup_fn};

    return 0;
}

/**
 * Remove a resource from automatic request cleanup.
 *
 * @param req Current HTTP request.
 * @param resource Previously deferred resource.
 * @return Detached resource or NULL when not registered.
 */
void* cHTTPX_Detach(chttpx_request_t* req, void* resource)
{
    if (!req || !resource)
        return NULL;

    for (chttpx_cleanup_block_t* block = req->_cleanup_entries; block; block = block->next)
    {
        for (size_t i = block->used; i; --i)
        {
            chttpx_cleanup_entry_t* entry = &block->entries[i - 1];
            if (entry->resource != resource)
                continue;

            entry->resource = NULL;
            if (i == block->used)
                --block->used;
            return resource;
        }
    }

    return NULL;
}

/**
 * Store or replace a named request context.
 *
 * Contexts are indexed through a small request-local hash table so lookup does
 * not grow linearly with the number of named contexts.
 *
 * @param req Current HTTP request.
 * @param name Context name.
 * @param value Application-owned value.
 * @param cleanup_fn Optional callback invoked when the context is replaced or cleaned up.
 * @return 0 on success, -1 on invalid input or allocation failure.
 */
int cHTTPX_ContextSet(chttpx_request_t* req, const char* name, void* value, chttpx_context_free_fn cleanup_fn)
{
    if (!req || !name || !*name)
        return -1;

    chttpx_context_table_t* table = context_table(req, 1);
    if (!table)
        return -1;

    size_t bucket = (size_t)(request_hash_string(name) % CHTTPX_CONTEXT_BUCKET_COUNT);
    chttpx_context_entry_t* entry = table->buckets[bucket];
    while (entry)
    {
        if (strcmp(entry->name, name) == 0)
        {
            if (entry->cleanup_fn && entry->value && entry->value != value)
                entry->cleanup_fn(entry->value);
            entry->value = value;
            entry->cleanup_fn = cleanup_fn;
            return 0;
        }
        entry = entry->next;
    }

    size_t name_size = strlen(name) + 1;
    if (name_size > SIZE_MAX - sizeof(*entry))
        return -1;

    entry = malloc(sizeof(*entry) + name_size);
    if (!entry)
        return -1;

    entry->value = value;
    entry->cleanup_fn = cleanup_fn;
    entry->next = table->buckets[bucket];
    memcpy(entry->name, name, name_size);
    table->buckets[bucket] = entry;
    return 0;
}

/**
 * Look up a named request context.
 *
 * @param req Current HTTP request.
 * @param name Context name.
 * @return Borrowed context value or NULL when absent.
 */
void* cHTTPX_ContextGet(chttpx_request_t* req, const char* name)
{
    chttpx_context_table_t* table = context_table(req, 0);
    if (!table || !name)
        return NULL;

    size_t bucket = (size_t)(request_hash_string(name) % CHTTPX_CONTEXT_BUCKET_COUNT);
    for (chttpx_context_entry_t* entry = table->buckets[bucket]; entry; entry = entry->next)
        if (strcmp(entry->name, name) == 0)
            return entry->value;

    return NULL;
}

/**
 * Detach a named request context without running its cleanup callback.
 *
 * @param req Current HTTP request.
 * @param name Context name.
 * @return Detached value owned by the caller or NULL when absent.
 */
void* cHTTPX_ContextDetach(chttpx_request_t* req, const char* name)
{
    chttpx_context_table_t* table = context_table(req, 0);
    if (!table || !name)
        return NULL;

    size_t bucket = (size_t)(request_hash_string(name) % CHTTPX_CONTEXT_BUCKET_COUNT);
    chttpx_context_entry_t** current = &table->buckets[bucket];
    while (*current)
    {
        if (strcmp((*current)->name, name) == 0)
        {
            chttpx_context_entry_t* detached = *current;
            void* value = detached->value;
            *current = detached->next;
            free(detached);
            return value;
        }
        current = &(*current)->next;
    }
    return NULL;
}

/**
 * Run all request-owned cleanup callbacks and release internal lookup state.
 *
 * @param req Request whose scoped resources must be released.
 */
void cHTTPX_RequestCleanup(chttpx_request_t* req)
{
    if (!req)
        return;

    chttpx_context_table_t* table = context_table(req, 0);
    if (table)
    {
        for (size_t bucket = 0; bucket < CHTTPX_CONTEXT_BUCKET_COUNT; ++bucket)
        {
            chttpx_context_entry_t* entry = table->buckets[bucket];
            while (entry)
            {
                chttpx_context_entry_t* next = entry->next;
                if (entry->cleanup_fn && entry->value)
                    entry->cleanup_fn(entry->value);
                free(entry);
                entry = next;
            }
        }
        free(table);
        req->_contexts = NULL;
    }

    if (req->context)
    {
        if (req->context_free)
            req->context_free(req->context);
        req->context = NULL;
        req->context_free = NULL;
    }

    while (req->_cleanup_entries)
    {
        chttpx_cleanup_block_t* block = req->_cleanup_entries;
        if (!block->used)
        {
            req->_cleanup_entries = block->next;
            pool_return(POOL_CLEANUP, block);
            continue;
        }

        chttpx_cleanup_entry_t entry = block->entries[--block->used];
        if (entry.resource)
            entry.cleanup_fn(entry.resource);
    }
}

/**
 * Extract a Bearer token from the Authorization request header.
 *
 * @param req Current HTTP request.
 * @return Borrowed token pointer or NULL when the header is absent/invalid.
 */
const char* cHTTPX_BearerToken(chttpx_request_t* req)
{
    const char* authorization = cHTTPX_HeaderGet(req, "Authorization");
    if (!authorization || strncasecmp(authorization, "Bearer ", 7) != 0 || authorization[7] == '\0')
        return NULL;
    return authorization + 7;
}

/**
 * Replay the request body through a bounded chunk callback.
 *
 * @param req Current HTTP request.
 * @param callback Function invoked for each body chunk.
 * @param user_data Caller value forwarded to callback.
 * @return 0 on success or -1 on invalid input, I/O error, or callback failure.
 */
int cHTTPX_OnBodyChunk(chttpx_request_t* req, chttpx_body_chunk_fn callback, void* user_data)
{
    if (!req || !callback)
        return -1;
    req->_body_chunk_fn = callback;
    req->_body_chunk_data = user_data;

    if (req->body && req->body_size)
    {
        size_t offset = 0;
        while (offset < req->body_size)
        {
            size_t size = req->body_size - offset;
            if (size > BUFFER_SIZE)
                size = BUFFER_SIZE;
            if (callback(req->body + offset, size, user_data) != 0)
                return -1;
            offset += size;
        }
    }
    else if (req->files_count && req->files[0].path)
    {
        FILE* file = fopen(req->files[0].path, "rb");
        if (!file)
            return -1;
        unsigned char buffer[BUFFER_SIZE];
        size_t size;
        while ((size = fread(buffer, 1, sizeof(buffer), file)) > 0)
        {
            if (callback(buffer, size, user_data) != 0)
            {
                fclose(file);
                return -1;
            }
        }
        if (ferror(file))
        {
            fclose(file);
            return -1;
        }
        fclose(file);
    }
    return 0;
}

/**
 * Record a bind/validate failure on the request.
 *
 * @param req Current HTTP request.
 * @param code Bind error code.
 * @param field Failing field name, or NULL.
 * @param num Optional numeric detail such as min/max length.
 * @return The same code, for direct return from callers.
 */
static int set_bind_error(chttpx_request_t* req, int code, const char* field, size_t num)
{
    if (!req)
        return code;

    req->error_code = code;
    req->error_num = num;
    req->error_field[0] = '\0';
    req->error_msg[0] = '\0';

    if (field)
        snprintf(req->error_field, sizeof(req->error_field), "%s", field);
    
    return code;
}

/**
 * Parse a JSON body into validation targets.
 *
 * @param req Current HTTP request.
 * @param fields Field definitions and output targets.
 * @param field_count Number of entries in fields.
 * @return cHTTPX_BIND_OK or a positive bind error code.
 */
int cHTTPX_Parse(chttpx_request_t* req, chttpx_validation_t* fields, size_t field_count)
{
    if (!req || !fields || !req->body)
        return set_bind_error(req, cHTTPX_BIND_INVALID_ARGUMENT, NULL, 0);

    /*
     * cJSON can parse a bounded byte range directly. Avoid duplicating the
     * complete request body only to append a temporary NUL terminator.
     */
    cJSON* json = cJSON_ParseWithLengthOpts((const char*)req->body, req->body_size, NULL, false);

    if (!json)
        return set_bind_error(req, cHTTPX_BIND_INVALID_JSON, NULL, 0);

    const char* failed_field = NULL;

    for (size_t i = 0; i < field_count; i++)
    {
        chttpx_validation_t* f = &fields[i];
        failed_field = f->name;
        cJSON* item = cJSON_GetObjectItem(json, f->name);

        if (!item)
            continue;

        f->present = 1;

        switch (f->type)
        {
        case FIELD_STRING:
            if (cJSON_IsString(item))
            {
                *(char**)f->target = cHTTPX_Strdup(req, item->valuestring);
                if (!*(char**)f->target)
                    goto memory_error;
            }
            else
                goto type_error;
            break;

        case FIELD_STRING_ARRAY:
            if (cJSON_IsArray(item))
            {
                size_t count = cJSON_GetArraySize(item);

                chttpx_string_array_t* arr = (chttpx_string_array_t*)f->target;
                arr->count = count;
                arr->items = cHTTPX_Alloc(req, sizeof(char*) * count);
                if (count && !arr->items)
                    goto memory_error;

                for (size_t j = 0; j < count; j++)
                {
                    cJSON* el = cJSON_GetArrayItem(item, j);
                    if (cJSON_IsString(el))
                    {
                        arr->items[j] = cHTTPX_Strdup(req, el->valuestring);
                        if (!arr->items[j])
                            goto memory_error;
                    }
                    else
                    {
                        goto type_error;
                    }
                }
            }
            else
                goto type_error;
            break;

        case FIELD_NUMBER:
            if (cJSON_IsNumber(item))
            {
                *(int*)f->target = 0;
                *(int*)f->target = item->valueint;
            }
            else
                goto type_error;
            break;

        case FIELD_NUMBER_ARRAY:
            if (cJSON_IsArray(item))
            {
                size_t count = cJSON_GetArraySize(item);

                chttpx_number_array_t* arr = (chttpx_number_array_t*)f->target;
                arr->count = count;
                arr->items = cHTTPX_Alloc(req, sizeof(int) * count);
                if (count && !arr->items)
                    goto memory_error;

                for (size_t j = 0; j < count; j++)
                {
                    cJSON* el = cJSON_GetArrayItem(item, j);
                    if (cJSON_IsNumber(el))
                    {
                        arr->items[j] = el->valueint;
                    }
                    else
                    {
                        goto type_error;
                    }
                }
            }
            else
                goto type_error;
            break;

        case FIELD_BOOL:
            if (cJSON_IsBool(item))
            {
                *(uint8_t*)f->target = 0;
                *(uint8_t*)f->target = cJSON_IsTrue(item);
            }
            else
                goto type_error;
            break;

        default:
            goto type_error;
        }
    }

    cJSON_Delete(json);
    return cHTTPX_BIND_OK;

memory_error:
    cJSON_Delete(json);
    return set_bind_error(req, cHTTPX_BIND_MEMORY, failed_field, 0);

type_error:
    cJSON_Delete(json);
    return set_bind_error(req, cHTTPX_BIND_TYPE, failed_field, 0);
}

/* Validator email string */
/**
 * Is valid email.
 *
 * @param email Parameter `email`.
 * @return Non-zero on success, 0 on failure, or a negative error code.
 */
static int is_valid_email(const char* email)
{
    if (!email)
        return 0;

    const char* at = strchr(email, '@');
    if (!at || at == email)
        return 0;

    const char* dot = strrchr(at, '.');
    if (!dot || dot == at + 1)
        return 0;

    for (const char* p = email; *p; p++)
    {
        if (!isalnum((unsigned char)*p) && *p != '@' && *p != '.' && *p != '_' && *p != '-')
            return 0;
    }

    return 1;
}

/**
 * Validate already parsed field values.
 *
 * @param req Current HTTP request.
 * @param fields Field definitions and parsed targets.
 * @param field_count Number of entries in fields.
 * @param l Unused; kept for source compatibility.
 * @return cHTTPX_BIND_OK or a positive bind error code.
 */
int cHTTPX_Validate(chttpx_request_t* req, chttpx_validation_t* fields, size_t field_count, const char* l)
{
    (void)l;
    if (!req || !fields)
        return set_bind_error(req, cHTTPX_BIND_INVALID_ARGUMENT, NULL, 0);

    for (size_t i = 0; i < field_count; i++)
    {
        chttpx_validation_t* f = &fields[i];

        if (f->required && !f->present)
            return set_bind_error(req, cHTTPX_BIND_REQUIRED, f->name, 0);

        if (!f->present)
            continue;

        if (f->type == FIELD_STRING)
        {
            char* v = *(char**)f->target;
            if (!v)
                return set_bind_error(req, cHTTPX_BIND_GENERIC, f->name, 0);

            if (f->normalizers & cHTTPX_TRIM)
            {
                char* start = v;
                while (*start && isspace((unsigned char)*start))
                    start++;
                if (start != v)
                    memmove(v, start, strlen(start) + 1);
                size_t trim_len = strlen(v);
                while (trim_len > 0 && isspace((unsigned char)v[trim_len - 1]))
                    v[--trim_len] = '\0';
            }

            if (f->normalizers & cHTTPX_LOWERCASE)
            {
                for (char* p = v; *p; p++)
                    *p = (char)tolower((unsigned char)*p);
            }
            else if (f->normalizers & cHTTPX_UPPERCASE)
            {
                for (char* p = v; *p; p++)
                    *p = (char)toupper((unsigned char)*p);
            }

            size_t len = strlen(v);

            if (f->min_length && len < f->min_length)
                return set_bind_error(req, cHTTPX_BIND_MIN_LENGTH, f->name, f->min_length);

            if (f->max_length && len > f->max_length)
                return set_bind_error(req, cHTTPX_BIND_MAX_LENGTH, f->name, f->max_length);

            if (f->validator == VALIDATOR_EMAIL && !is_valid_email(v))
                return set_bind_error(req, cHTTPX_BIND_INVALID_EMAIL, f->name, 0);

            if (f->custom_validator && !f->custom_validator(v, req->error_msg, sizeof(req->error_msg)))
            {
                req->error_code = cHTTPX_BIND_GENERIC;
                req->error_num = 0;
                snprintf(req->error_field, sizeof(req->error_field), "%s", f->name ? f->name : "");
                return cHTTPX_BIND_GENERIC;
            }
        }
    }

    return cHTTPX_BIND_OK;
}

/**
 * Parse and validate a JSON request body.
 *
 * @param req Current HTTP request.
 * @param fields Field definitions and output targets.
 * @param field_count Number of field definitions.
 * @return cHTTPX_BIND_OK or a positive bind error code.
 */
int cHTTPX_BindJSON(chttpx_request_t* req, chttpx_validation_t* fields, size_t field_count)
{
    int result = cHTTPX_Parse(req, fields, field_count);
    if (result != cHTTPX_BIND_OK)
        return result;
    return cHTTPX_Validate(req, fields, field_count, NULL);
}
