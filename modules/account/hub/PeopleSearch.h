#pragma once
#include "core/directory/DirectoryWords.h"
#include "core/directory/IPeopleDirectory.h"
#include "account/types/Names.h"

#include <string>
#include <vector>

namespace pp::core {
class IdentityStore;
} // namespace pp::core

namespace pp::account {

/**
 * What the people search reads, filled by whoever holds them (the conversations hub today): the directory, null when
 * no HTTP directory provider is configured, and our own identities, to drop them from the hits (null: none dropped).
 */
struct PeopleSearchSources {
  IPeopleDirectory* directory = nullptr;
  IdentityStore* identity = nullptr;
};

/**
 * The directory search both the assistant's "find someone" and the contacts page's "add contact" use:
 * a full Account ID ("account:…") is looked up exactly (not found = empty), anything else is searched,
 * our own identities are dropped, and exact nickname / display-name matches come first.
 */
Roe<std::vector<core::DirectoryHit>> SearchDirectoryPeople(const PeopleSearchSources& sources,
                                                           const std::string& query);

} // namespace pp::account
