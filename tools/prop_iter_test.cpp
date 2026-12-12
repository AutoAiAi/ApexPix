// prop_iter_test.cpp —— 验证 librevenge 属性列表迭代器在本构建下是否正常
#include <cstdio>
#include <librevenge/librevenge.h>

using namespace librevenge;

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    RVNGPropertyList props;
    props.insert("svg:x", 1.5);
    props.insert("draw:fill", "solid");
    props.insert("draw:fill-color", "#ff0000");
    printf("count-ish start\n");
    int n = 0;
    for (RVNGPropertyList::Iter i(props); i.next();) {
        printf("prop[%d] key=%s\n", n, i.key());
        if (++n > 20) { printf("LOOP!\n"); break; }
    }
    printf("iterated n=%d\n", n);
    const RVNGProperty *p = props["svg:x"];
    printf("svg:x=%s\n", p ? p->getStr().cstr() : "(null)");
    return 0;
}
