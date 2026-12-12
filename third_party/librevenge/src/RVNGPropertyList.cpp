/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: t; c-basic-offset: 4 -*- */
/* librevenge
 * Version: MPL 2.0 / LGPLv2.1+
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 * Major Contributor(s):
 * Copyright (C) 2004 William Lachance (wrlach@gmail.com)
 * Copyright (C) 2005 Net Integration Technologies (http://www.net-itech.com)
 * Copyright (C) 2006 Fridrich Strba (fridrich.strba@bluewin.ch)
 *
 * For minor contributions see the git repository.
 *
 * Alternatively, the contents of this file may be used under the terms
 * of the GNU Lesser General Public License Version 2.1 or later
 * (LGPLv2.1+), in which case the provisions of the LGPLv2.1+ are
 * applicable instead of those above.
 */

#include <librevenge/librevenge.h>

#include <map>
#include <memory>
#include <string>
#include <utility>

#include <cctype>
#include <cstdlib>

namespace
{

bool isSpace(const char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool findDouble(const librevenge::RVNGString &str, double &res, librevenge::RVNGUnit &unit)
{
	if (str.empty())
		return false;

	const char *first = str.cstr();
	const char *const last = first + str.size();

	char *end = nullptr;
	const double value = std::strtod(first, &end);
	if (end == first)
		return false;

	const char *p = end;
	while (p != last && isSpace(*p))
		++p;

	using namespace librevenge;
	double ratio = 1;
	if (last - p >= 2 && p[0] == 'p' && p[1] == 't')
	{
		unit = RVNG_POINT;
		p += 2;
	}
	else if (last - p >= 2 && p[0] == 'i' && p[1] == 'n')
	{
		unit = RVNG_INCH;
		p += 2;
	}
	else if (p != last && p[0] == '*')
	{
		unit = RVNG_TWIP;
		p += 1;
	}
	else if (p != last && p[0] == '%')
	{
		unit = RVNG_PERCENT;
		ratio = 100.0;
		p += 1;
	}
	else if (last - p >= 2 && p[0] == 'c' && p[1] == 'm')
	{
		unit = RVNG_INCH;
		ratio = 2.54;
		p += 2;
	}
	else if (last - p >= 2 && p[0] == 'm' && p[1] == 'm')
	{
		unit = RVNG_INCH;
		ratio = 25.4;
		p += 2;
	}
	else
		unit = RVNG_GENERIC;

	while (p != last && isSpace(*p))
		++p;

	if (p != last)
		return false;

	res = value / ratio;
	return true;
}

bool findInt(const librevenge::RVNGString &str, int &res)
{
	if (str.empty())
		return false;

	const char *first = str.cstr();
	const char *const last = first + str.size();

	char *end = nullptr;
	const long value = std::strtol(first, &end, 10);
	if (end == first)
		return false;

	const char *p = end;
	while (p != last && isSpace(*p))
		++p;
	if (p != last)
		return false;

	res = (int)value;
	return true;
}

bool findBool(const librevenge::RVNGString &str, bool &res)
{
	if (str.empty())
		return false;

	std::string value(str.cstr(), str.size());
	std::string::size_type begin = 0;
	while (begin < value.size() && isSpace(value[begin]))
		++begin;
	std::string::size_type end = value.size();
	while (end > begin && isSpace(value[end - 1]))
		--end;
	value = value.substr(begin, end - begin);
	for (std::string::size_type i = 0; i < value.size(); ++i)
		value[i] = (char)std::tolower((unsigned char)value[i]);

	if (value == "true")
	{
		res = true;
		return true;
	}
	if (value == "false")
	{
		res = false;
		return true;
	}

	return false;
}

} // anonymous namespace

namespace librevenge
{

class RVNGPropertyListElement
{
public:
	RVNGPropertyListElement() : m_prop(nullptr), m_vec(nullptr) {}
	RVNGPropertyListElement(const RVNGPropertyListElement &elem)
		: m_prop(elem.m_prop ? elem.m_prop->clone() : nullptr),
		  m_vec(elem.m_vec ? static_cast<RVNGPropertyListVector *>(elem.m_vec->clone()) : nullptr) {}
	/*
	 * Caution, following constructor does not allocate memory but takes as
	 * arguments pre-allocated memory that this class takes ownership of.
	 * Deallocating this memory outside this class can result in double free.
	 */
	RVNGPropertyListElement(RVNGProperty *prop, RVNGPropertyListVector *vec)
		: m_prop(prop), m_vec(vec) {}
	~RVNGPropertyListElement()
	{
	}
	RVNGPropertyListElement &operator=(const RVNGPropertyListElement &elem)
	{
		m_prop.reset(elem.m_prop ? elem.m_prop->clone() : nullptr);
		m_vec.reset(elem.m_vec ? static_cast<RVNGPropertyListVector *>(elem.m_vec->clone()) : nullptr);
		return *this;
	}
	std::unique_ptr<RVNGProperty> m_prop;
	std::unique_ptr<RVNGPropertyListVector> m_vec;
};

class RVNGPropertyListImpl
{
public:
	RVNGPropertyListImpl() : m_map() {}
	RVNGPropertyListImpl(const RVNGPropertyListImpl &plist) : m_map(plist.m_map) {}
	~RVNGPropertyListImpl() {}
	RVNGPropertyListImpl &operator=(const RVNGPropertyListImpl &plist);
	void insert(const char *name, RVNGProperty *prop);
	void insert(const char *name, RVNGPropertyListVector *vec);
	const RVNGProperty *operator[](const char *name) const;
	const RVNGPropertyListVector *child(const char *name) const;
	void remove(const char *name);
	void clear();
	bool empty() const;

	mutable std::map<std::string, RVNGPropertyListElement> m_map;
};

RVNGPropertyListImpl &RVNGPropertyListImpl::operator=(const RVNGPropertyListImpl &plist)
{
	m_map = plist.m_map;
	return *this;
}

const RVNGProperty *RVNGPropertyListImpl::operator[](const char *name) const
{
	auto i = m_map.find(name);
	if (i != m_map.end())
		return i->second.m_prop.get();
	return nullptr;
}

const RVNGPropertyListVector *RVNGPropertyListImpl::child(const char *name) const
{
	auto i = m_map.find(name);
	if (i != m_map.end())
	{
		return i->second.m_vec.get();
	}

	return nullptr;
}

void RVNGPropertyListImpl::insert(const char *name, RVNGProperty *prop)
{
	auto i = m_map.lower_bound(name);
	if (i != m_map.end() && !(m_map.key_comp()(name, i->first)))
	{
		i->second.m_vec = nullptr;
		i->second.m_prop.reset(prop);
		return;
	}
	m_map.insert(i, std::map<std::string, RVNGPropertyListElement>::value_type(name, RVNGPropertyListElement(prop, nullptr)));
}

void RVNGPropertyListImpl::insert(const char *name, RVNGPropertyListVector *vec)
{
	auto i = m_map.lower_bound(name);
	if (i != m_map.end() && !(m_map.key_comp()(name, i->first)))
	{
		i->second.m_prop = nullptr;
		i->second.m_vec.reset(vec);
		return;
	}
	m_map.insert(i, std::map<std::string, RVNGPropertyListElement>::value_type(name, RVNGPropertyListElement(nullptr, vec)));
}

void RVNGPropertyListImpl::remove(const char *name)
{
	auto i = m_map.find(name);
	if (i != m_map.end())
	{
		m_map.erase(i);
	}
}

void RVNGPropertyListImpl::clear()
{
	m_map.clear();
}

bool RVNGPropertyListImpl::empty() const
{
	return m_map.empty();
}

RVNGPropertyList::RVNGPropertyList() :
	m_impl(new RVNGPropertyListImpl())
{
}

RVNGPropertyList::RVNGPropertyList(const RVNGPropertyList &propList) :
	m_impl(new RVNGPropertyListImpl(*(propList.m_impl)))
{
}

RVNGPropertyList::~RVNGPropertyList()
{
	delete m_impl;
}

void RVNGPropertyList::insert(const char *name, RVNGProperty *prop)
{
	m_impl->insert(name, prop);
}

void RVNGPropertyList::insert(const char *name, const int val)
{
	m_impl->insert(name, RVNGPropertyFactory::newIntProp(val));
}

void RVNGPropertyList::insert(const char *name, const bool val)
{
	m_impl->insert(name, RVNGPropertyFactory::newBoolProp(val));
}

void RVNGPropertyList::insert(const char *name, const char *val)
{
	insert(name, RVNGString(val));
}

void RVNGPropertyList::insert(const char *name, const RVNGString &val)
{
	int valInt = 0;
	if (findInt(val, valInt))
	{
		insert(name, valInt);
		return;
	}
	double valDouble = 0.0;
	RVNGUnit valUnit;
	if (findDouble(val, valDouble, valUnit))
	{
		insert(name, valDouble, valUnit);
		return;
	}
	bool valBool = false;
	if (findBool(val, valBool))
	{
		insert(name, valBool);
		return;
	}
	m_impl->insert(name, RVNGPropertyFactory::newStringProp(val));
}

void RVNGPropertyList::insert(const char *name, const unsigned char *buffer, const unsigned long bufferSize)
{
	m_impl->insert(name, RVNGPropertyFactory::newBinaryDataProp(buffer, bufferSize));
}

void RVNGPropertyList::insert(const char *name, const RVNGBinaryData &data)
{
	m_impl->insert(name, RVNGPropertyFactory::newBinaryDataProp(data));
}

void RVNGPropertyList::insert(const char *name, const double val, const RVNGUnit units)
{
	if (units == RVNG_INCH)
		m_impl->insert(name, RVNGPropertyFactory::newInchProp(val));
	else if (units == RVNG_PERCENT)
		m_impl->insert(name, RVNGPropertyFactory::newPercentProp(val));
	else if (units == RVNG_POINT)
		m_impl->insert(name, RVNGPropertyFactory::newPointProp(val));
	else if (units == RVNG_TWIP)
		m_impl->insert(name, RVNGPropertyFactory::newTwipProp(val));
	else if (units == RVNG_GENERIC)
		m_impl->insert(name, RVNGPropertyFactory::newDoubleProp(val));
}

void RVNGPropertyList::insert(const char *name, const RVNGPropertyListVector &vec)
{
	m_impl->insert(name, static_cast<RVNGPropertyListVector *>(vec.clone()));
}

void RVNGPropertyList::remove(const char *name)
{
	m_impl->remove(name);
}

const RVNGPropertyList &RVNGPropertyList::operator=(const RVNGPropertyList &propList)
{
	RVNGPropertyList tmp(propList);
	std::swap(m_impl, tmp.m_impl);
	return *this;
}

const RVNGProperty *RVNGPropertyList::operator[](const char *name) const
{
	return (*m_impl)[name];
}

const RVNGPropertyListVector *RVNGPropertyList::child(const char *name) const
{
	return m_impl->child(name);
}

void RVNGPropertyList::clear()
{
	m_impl->clear();
}

bool RVNGPropertyList::empty() const
{
	return m_impl->empty();
}


RVNGString RVNGPropertyList::getPropString() const
{
	RVNGString propString;
	RVNGPropertyList::Iter i(*this);
	if (!i.last())
	{
		propString.append(i.key());
		propString.append(": ");
		if (i.child())
			propString.append(i.child()->getPropString().cstr());
		else
			propString.append(i()->getStr().cstr());
		for (; i.next();)
		{
			propString.append(", ");
			propString.append(i.key());
			propString.append(": ");
			if (i.child())
				propString.append(i.child()->getPropString().cstr());
			else
				propString.append(i()->getStr().cstr());
		}
	}
	return propString;
}

#if 0
void RVNGPropertyList::swap(RVNGPropertyList &other)
{
	std::swap(m_impl, other.m_impl);
}
#endif

class RVNGPropertyListIterImpl
{
public:
	RVNGPropertyListIterImpl(const RVNGPropertyListImpl *impl);
	void rewind();
	bool next();
	bool last();
	const RVNGProperty *operator()() const;
	const RVNGPropertyListVector *child() const;
	const char *key() const;

private:
	// not implemented
	RVNGPropertyListIterImpl(const RVNGPropertyListIterImpl &other);
	RVNGPropertyListIterImpl &operator=(const RVNGPropertyListIterImpl &other);

private:
	bool m_imaginaryFirst;
	std::map<std::string, RVNGPropertyListElement>::iterator m_iter;
	std::map<std::string, RVNGPropertyListElement> *m_map;
};


RVNGPropertyListIterImpl::RVNGPropertyListIterImpl(const RVNGPropertyListImpl *impl) :
	m_imaginaryFirst(false),
	m_iter(impl->m_map.begin()),
	m_map(&impl->m_map)
{
}

void RVNGPropertyListIterImpl::rewind()
{
	// rewind to an imaginary element that preceeds the first one
	m_imaginaryFirst = true;
	m_iter = m_map->begin();
}

bool RVNGPropertyListIterImpl::next()
{
	if (!m_imaginaryFirst)
		++m_iter;
	if (m_iter==m_map->end())
		return false;
	m_imaginaryFirst = false;

	return true;
}

bool RVNGPropertyListIterImpl::last()
{
	return m_iter == m_map->end();
}

const RVNGProperty *RVNGPropertyListIterImpl::operator()() const
{
	if (m_iter->second.m_prop)
		return m_iter->second.m_prop.get();
	if (m_iter->second.m_vec)
		return m_iter->second.m_vec.get();
	return nullptr;
}

const RVNGPropertyListVector *RVNGPropertyListIterImpl::child() const
{
	if (m_iter->second.m_vec)
		return m_iter->second.m_vec.get();
	return nullptr;
}

const char *RVNGPropertyListIterImpl::key() const
{
	return m_iter->first.c_str();
}

RVNGPropertyList::Iter::Iter(const RVNGPropertyList &propList) :
	m_iterImpl(new RVNGPropertyListIterImpl(propList.m_impl))
{
}

RVNGPropertyList::Iter::~Iter()
{
	delete m_iterImpl;
}

void RVNGPropertyList::Iter::rewind()
{
	// rewind to an imaginary element that preceeds the first one
	m_iterImpl->rewind();
}

bool RVNGPropertyList::Iter::next()
{
	return m_iterImpl->next();
}

bool RVNGPropertyList::Iter::last()
{
	return m_iterImpl->last();
}

const RVNGProperty *RVNGPropertyList::Iter::operator()() const
{
	return (*m_iterImpl)();
}

const RVNGPropertyListVector *RVNGPropertyList::Iter::child() const
{
	return m_iterImpl->child();
}

const char *RVNGPropertyList::Iter::key() const
{
	return m_iterImpl->key();
}

}

/* vim:set shiftwidth=4 softtabstop=4 noexpandtab: */
