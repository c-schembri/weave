#include <weave/task.hpp>
#include <stdexcept>
#include <string>
#include <vector>

struct Unwound {
  int &count;

  ~Unwound()
  {
    ++count;
  }
};

static int read(const std::vector<int> &values, int &unwound)
{
  Unwound guard{unwound};
  return values.at(3);
}

int main()
{
  int unwound = 0;
  std::vector<int> values{1, 2, 3};
  try {
    return read(values, unwound);
  } catch (const std::out_of_range &) {
  }
  try {
    throw std::runtime_error("consumer");
  } catch (const std::exception &error) {
    return unwound == 1 && error.what() == std::string("consumer") ? 0 : 1;
  }
}
